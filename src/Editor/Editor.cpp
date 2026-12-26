#include "assets/ProjectAssetRename.h"
#include "Editor/InspectorLayout.h"
#include "assets/ProjectAssetDeletion.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/ProjectTextureImportService.h"
#include "Core/Log.h"
#include "Editor.h"
#include "Editor/ExposureControls.h"
#include "Physics/MovingSolidParticipation.h"
#include "ViewportCameraInput.h"
#include "SceneViewportLayout.h"
#include "GroupTransform.h"
#include "ScenePrimitiveCreation.h"
#include "SceneCreateMenu.h"

#include "ViewportPicking.h"
#include "InspectorNumericDrag.h"
#include "Debug/DebugUI.h"

#include "Math/Math.h"

#include "DemoContent/IDemoScene.h"
#include "DemoContent/DemoSceneManager.h"
#include "DemoContent/FileBackedDemoScene.h"

#include "Project/ProjectContext.h"
#include "Project/ProjectPaths.h"

#include "Renderer/Mesh.h"
#include "Renderer/Renderer.h"

#include "Scene/DirectionalLight.h"
#include "Scene/Scene.h"
#include "Scene/SceneOrderMove.h"

#include "imgui.h"
#include <type_traits>
#include "imgui_internal.h"
#include "ImGuizmo.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>
#include <unordered_map>

namespace
{
    bool SameHistoryTransform(const Transform& left, const Transform& right);
    float ViewportCameraSpeed()
    {
        const bool fast = ImGui::IsKeyDown(ImGuiKey_LeftShift) || ImGui::IsKeyDown(ImGuiKey_RightShift);
        return fast ? 15.0f : 5.0f;
    }

    using PickingRay = ViewportPicking::Ray;

    using ViewportPicking::BuildPickingRay;

    bool IsFinitePosition(const Vector3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    using RaycastVector = ViewportPicking::DoubleVector;

    bool RaycastObject(const PickingRay& ray, const RenderSlotRow& object,
        const ImportedMesh& geometry, double& nearestDistance)
    {
        // The scene owns immutable CPU arrays for this resident mesh. No pointer
        // escapes this synchronous main-thread query or a scene mutation boundary.
        if(!object.GetMesh() || object.GetMesh()->GetVertexCount() != geometry.vertices.size() ||
            object.GetMesh()->GetIndexCount() != geometry.indices.size())
        {
            return false;
        }
        return ViewportPicking::IntersectMesh(ray, object.GetPresentationTransform().currentModel, object.GetMesh()->GetBounds(),
            geometry, object.GetMesh()->IsIndexed(), object.GetMesh()->GetMetadata().submeshes, nearestDistance);
    }

    bool IntersectPlacementPlane(const PickingRay& ray, const Vector3& point, const Vector3& normal,
        double& distance)
    {
        const double denominator = RaycastVector(normal).Dot(RaycastVector(ray.direction));

        if(!std::isfinite(denominator) || std::abs(denominator) < 1e-8)
        {
            return false;
        }

        distance = (RaycastVector(point) - RaycastVector(ray.origin)).Dot(RaycastVector(normal)) / denominator;
        return std::isfinite(distance) && distance > 0 && distance <= ray.maxDistance;
    }

    bool FindMeshDropPosition(const FileBackedDemoScene& owner, float mouseX, float mouseY,
        float width, float height, Vector3& position)
    {
        const auto& scene = owner.GetScene();
        const auto& camera = owner.GetViewSettings().GetCamera();
        const Vector3 forward = (camera.GetTarget() - camera.GetPosition()).Normalized();

        if(!IsFinitePosition(forward) || forward.Length() < 0.5f ||
            Vector3::Cross({0, 1, 0}, forward).Length() < 1e-6f)
        {
            return false;
        }

        PickingRay ray;

        if(!BuildPickingRay(camera, mouseX, mouseY, width, height, ray))
        {
            return false;
        }

        double distance = ray.maxDistance;
        bool hit = false;

        for(const auto& object : scene.GetSlots())
        {
            const auto* geometry = object.GetMesh() ? owner.GetMeshGeometry(*object.GetMesh()) : nullptr;

            if(geometry && RaycastObject(ray, object, *geometry, distance))
            {
                hit = true;
            }
        }

        // Camera::GetViewMatrix establishes +Y up. Ground is the XZ plane at
        // y=0. Last fallback is perpendicular to view, 10 engine units ahead.
        if(!hit && !IntersectPlacementPlane(ray, {}, {0, 1, 0}, distance) &&
            !IntersectPlacementPlane(ray, camera.GetPosition() + forward * 10.0f, forward, distance))
        {
            return false;
        }

        position = {static_cast<float>(ray.origin.x + double(ray.direction.x) * distance),
            static_cast<float>(ray.origin.y + double(ray.direction.y) * distance),
            static_cast<float>(ray.origin.z + double(ray.direction.z) * distance)};
        return IsFinitePosition(position) &&
            RaycastVector(position - camera.GetPosition()).Dot(RaycastVector(forward)) > 0;
    }

    size_t PickObject(
        const IDemoScene& owner,
        float mouseX,
        float mouseY,
        float viewportWidth,
        float viewportHeight,
        const std::function<size_t(size_t)>& runtimeSlotOwner = {})
    {
        const auto& scene = owner.GetScene();
        PickingRay ray{};

        if (!BuildPickingRay(owner.GetViewSettings().GetCamera(), mouseX, mouseY, viewportWidth, viewportHeight, ray))
        {
            return (std::numeric_limits<size_t>::max)();
        }

        const auto& objects = scene.GetSlots();

        const size_t picked = ViewportPicking::PickNearest(objects.size(), ray.maxDistance, [&](size_t index, double& nearest)
        {
            // Runtime slots (gameplay spawns) present no authored object to select; a Thread Set's cells pick their set.
            if(scene.IsRuntimeSlot(index) &&
                (!runtimeSlotOwner || runtimeSlotOwner(index) == (std::numeric_limits<size_t>::max)()))
            {
                return false;
            }

            const auto& object = objects[index];
            const auto* geometry = object.GetMesh() ? owner.GetMeshGeometry(*object.GetMesh()) : nullptr;
            // Pending/GPU-only geometry is skipped, never promoted from an AABB hit.
            return geometry && RaycastObject(ray, object, *geometry, nearest);
        });

        return picked < objects.size() && scene.IsRuntimeSlot(picked) && runtimeSlotOwner ? runtimeSlotOwner(picked) : picked;
    }
}

bool Editor::RequestApplicationClose()
{
    QueueFileRequest(FileRequest{FileRequestType::Exit, {}});
    return false;
}

bool Editor::QueueFileRequest(FileRequest request)
{
    // A read-only World preview can always be left; only a running simulation or a pending operation holds the scene.
    if(m_sceneOperationPending || m_fileRequest || m_materialLeaveAction != MaterialLeaveAction::None ||
        IsSceneSimulationLocked())
    {
        ReportLifecycleMessage("Finish the pending operation and stop Game Play or physics before leaving the scene.");
        return false;
    }

    m_fileRequest = std::move(request);
    return true;
}

void Editor::ReportLifecycleMessage(std::string message)
{
    m_lifecycleMessage = std::move(message);
}

bool Editor::TakeApplicationCloseApproval()
{
    return std::exchange(m_applicationCloseApproved, false);
}

std::optional<Editor::FileRequest> Editor::TakeFileRequest()
{
    // PS.3: leaving the project (Exit, New or Open Project) with an unsaved Project Settings draft asks first; the
    // request stays held until the draft is saved or discarded, and Keep Editing drops it.
    const bool leavesProject = m_fileRequest && (m_fileRequest->type == FileRequestType::Exit ||
        m_fileRequest->type == FileRequestType::NewProject || m_fileRequest->type == FileRequestType::OpenProject);

    if(leavesProject && HasUnsavedProjectSettings())
    {
        if(m_projectSettingsCloseAction == ProjectSettingsCloseAction::None && !m_projectSettingsSavePending)
        {
            m_projectSettingsCloseAction = ProjectSettingsCloseAction::LeaveProject;
            m_showProjectSettings = true;
        }

        return std::nullopt;
    }

    if(m_fileRequest && (m_fileRequest->type != FileRequestType::Save && m_fileRequest->type != FileRequestType::SaveAs) &&
        m_inspectorPanel.HasUnsavedChanges())
    {
        if(m_materialLeaveAction == MaterialLeaveAction::None)
        {
            m_materialLeaveAction = MaterialLeaveAction::Scene;
        }

        return std::nullopt;
    }

    // Asset editor tabs: the tabs belong to the project, so leaving it asks about each unsaved tab in turn.
    if(leavesProject && m_materialLeaveAction == MaterialLeaveAction::None)
    {
        for(const auto& tab : m_assetTabs.GetTabs())
        {
            if(tab->material && tab->material->HasUnsavedChanges())
            {
                m_leaveSession = tab->material;
                m_materialLeaveAction = MaterialLeaveAction::Scene;
                return std::nullopt;
            }
        }
    }

    if(m_materialLeaveAction != MaterialLeaveAction::None)
    {
        return std::nullopt;
    }

    return std::exchange(
        m_fileRequest,
        std::nullopt);
}

std::optional<AssetBrowser::MaterialCreationRequest> Editor::TakeMaterialCreationRequest()
{
    return m_assetBrowser.TakeMaterialCreationRequest();
}

std::optional<AssetBrowser::AcousticMaterialCreationRequest> Editor::TakeAcousticMaterialCreationRequest()
{
    return m_assetBrowser.TakeAcousticMaterialCreationRequest();
}

void Editor::OnMaterialCreationCompleted(
    const std::filesystem::path& relativePath,
    const std::string& error)
{
    m_assetBrowser.OnMaterialCreationCompleted(relativePath, error);
}

bool Editor::HasFileRequest(FileRequestType type) const noexcept
{
    return m_fileRequest && m_fileRequest->type == type;
}

void Editor::DrawLifecycleWindows(const IDemoScene& demoScene, const DebugUI& debugUI)
{
    DrawProjectSettings(demoScene, debugUI);
    DrawFileAssociation();
    DrawProjectOwnershipLost();

    if(!m_lifecycleMessage.empty())
    {
        bool visible = true;
        ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_FirstUseEver);

        if(ImGui::Begin("Scene and project status", &visible, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::PushTextWrapPos(490);
            ImGui::TextUnformatted(m_lifecycleMessage.c_str());
            ImGui::PopTextWrapPos();

            if(ImGui::Button("Dismiss"))
            {
                visible = false;
            }
        }

        ImGui::End();

        if(!visible)
        {
            m_lifecycleMessage.clear();
        }
    }
}

void Editor::DrawMainMenu(
    const IDemoScene& demoScene,
    DemoSceneManager& sceneManager,
    DebugUI& debugUI)
{
    if (!ImGui::BeginMainMenuBar())
    {
        return;
    }

    if(ImGui::BeginMenu("File"))
    {
        ImGui::BeginDisabled(m_sceneOperationPending || m_fileRequest.has_value() ||
            m_materialLeaveAction != MaterialLeaveAction::None || IsSceneSimulationLocked());

        if(ImGui::MenuItem("New Scene"))
        {
            QueueFileRequest(FileRequest{FileRequestType::New, {}});
        }

        if(ImGui::MenuItem("Open Scene..."))
        {
            QueueFileRequest(FileRequest{FileRequestType::Load, {}});
        }

        const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene);
        ImGui::BeginDisabled(!owner || owner->IsArchiveActivation());

        if(ImGui::MenuItem("Save Scene", "Ctrl+S"))
        {
            QueueFileRequest(FileRequest{FileRequestType::Save, {}});
        }

        if(ImGui::MenuItem("Save Scene As..."))
        {
            QueueFileRequest(FileRequest{FileRequestType::SaveAs, {}});
        }

        ImGui::EndDisabled();
        ImGui::Separator();

        if(ImGui::MenuItem("New Project..."))
        {
            QueueFileRequest(FileRequest{FileRequestType::NewProject, {}});
        }

        if(ImGui::MenuItem("Open Project..."))
        {
            QueueFileRequest(FileRequest{FileRequestType::OpenProject, {}});
        }

        ImGui::Separator();

        if(ImGui::MenuItem("Exit"))
        {
            RequestApplicationClose();
        }

        ImGui::EndDisabled();
        ImGui::EndMenu();
    }

    // PS.3: Edit holds the project-wide settings (File keeps scene and project lifecycle).
    if(ImGui::BeginMenu("Edit"))
    {
        if(ImGui::MenuItem("Project Settings"))
        {
            OpenProjectSettings();
        }

        ImGui::EndMenu();
    }

    // Physical sky S1: the open level's environment. Sky is its first entry (the other environment groups join it later).
    if(ImGui::BeginMenu("Level"))
    {
        ImGui::MenuItem("Sky", nullptr, &m_showSkyWindow);
        ImGui::MenuItem("World", nullptr, &m_showWorldWindow);
        ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("Editor"))
    {
        ImGui::MenuItem("Scene Inspector", nullptr, &m_showEditorPanel);
        ImGui::BeginDisabled(m_materialLeaveAction != MaterialLeaveAction::None);

        if(ImGui::MenuItem("Inspector", nullptr, m_workspace.InspectorVisible()))
        {
            if(m_workspace.InspectorVisible() && m_inspectorPanel.HasUnsavedChanges())
            {
                m_materialLeaveAction = MaterialLeaveAction::Hide;
            }
            else
            {
                m_workspace.InspectorVisible() = !m_workspace.InspectorVisible();
            }
        }

        ImGui::EndDisabled();
        ImGui::MenuItem("Hierarchy", nullptr, &m_workspace.HierarchyVisible());
        ImGui::MenuItem("Asset Browser", nullptr, &m_workspace.AssetBrowserVisible());
        ImGui::MenuItem("Voxels", nullptr, &m_showVoxelWindow);
        ImGui::MenuItem("Air", nullptr, &m_showAirWindow);
        ImGui::Separator();

        if(ImGui::MenuItem("Windows File Association..."))
        {
            m_showFileAssociation = true;
            m_fileAssociationStatusRead = false;
        }

        ImGui::Separator();

        const std::string_view activeSceneName = sceneManager.GetActiveSceneName();

        ImGui::BeginDisabled(m_sceneOperationPending || m_fileRequest.has_value() || m_materialLeaveAction != MaterialLeaveAction::None);

        if (ImGui::BeginCombo("Demo Scene", activeSceneName.data()))
        {
            // ECS phase 9 (9h-6): the built-in scenes shipped with the Editor (they replace the procedural demos).
            for (const std::string_view name : sceneManager.GetAvailableScenes())
            {
                const bool isSelected = name == activeSceneName;

                if (ImGui::Selectable(std::string(name).c_str(), isSelected))
                {
                    QueueFileRequest(FileRequest{FileRequestType::Demo, {}, std::string(name)});
                }

                if (isSelected)
                {
                    ImGui::SetItemDefaultFocus();
                }
            }

            ImGui::EndCombo();
        }

        ImGui::EndDisabled();

        ImGui::EndMenu();
    }

    if(ImGui::BeginMenu("Build"))
    {
        if(ImGui::MenuItem("Build")) m_showBuildGame=true;
        ImGui::Separator();
        // M8.3: started at the next acoustic poll, which has the mutable scene this menu lacks. StartReflectionBake refuses, with
        // the reason, while acoustic meshes are not ready.
        const bool canBake = m_audioSystem && m_audioSystem->GetSteamAudioStatus() == Audio::SteamAudioStatus::Active &&
            !m_reflectionBake && !m_probeGeneration && !IsSceneEditingLocked();

        if(ImGui::MenuItem("Bake All Reflections", nullptr, false, canBake))
        {
            m_bakeAllRequest = false;
        }

        if(ImGui::MenuItem("Force Rebake All Reflections", nullptr, false, canBake))
        {
            m_bakeAllRequest = true;
        }

        ImGui::Separator();
        // VX.4C.1: started at the next voxel poll, which has the registry this menu lacks.
        if(ImGui::MenuItem("Bake Voxels", nullptr, false, !m_voxelBake && !m_voxelBakeRequested && !IsSceneEditingLocked()))
        {
            m_voxelBakeRequested = true;
            m_showVoxelWindow = true;
        }

        if(ImGui::MenuItem("Cancel Voxel Bake", nullptr, false, m_voxelBake.has_value()))
        {
            m_voxelBake->job->Cancel();
        }

        ImGui::EndMenu();
    }

    // Threads (design 3.1): the Tools menu holds the Editor's authoring tools.
    if(ImGui::BeginMenu("Tools"))
    {
        ImGui::MenuItem("Threads", nullptr, &m_threads.windowOpen);
        ImGui::MenuItem("Accumulation Paint", nullptr, &m_accumulationBrush.windowOpen);
        ImGui::MenuItem("World Map", nullptr, &m_worldMap.open);
        ImGui::Separator();

        if(ImGui::MenuItem("Migrate Material UV Tiling..."))
        {
            m_uvMigration.open = true;
            m_uvMigration.scanned = false;
        }

        ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("Debug"))
    {
        debugUI.DrawMenu();
        ImGui::EndMenu();
    }

    DrawPhysicsControls();
    ImGui::EndMainMenuBar();
}

void Editor::DrawResolutionInfo(const ImVec2& position) const
{
    const ViewportResolutionInfo& info = m_viewportResolutionInfo;

    if(info.outputWidth == 0 || info.outputHeight == 0)
    {
        return;
    }

    // The effective scale is reported per axis as the renderer chose the extents; equal axes print once.
    const double scaleX = 100.0 * info.renderWidth / info.outputWidth;
    const double scaleY = 100.0 * info.renderHeight / info.outputHeight;
    char lines[4][96]{};
    std::snprintf(lines[0], sizeof(lines[0]), "Output   %u x %u", info.outputWidth, info.outputHeight);
    std::snprintf(lines[1], sizeof(lines[1]), "Render   %u x %u", info.renderWidth, info.renderHeight);

    if(std::abs(scaleX - scaleY) < 0.05)
    {
        std::snprintf(lines[2], sizeof(lines[2]), "Scale    %.1f%%", scaleX);
    }
    else
    {
        std::snprintf(lines[2], sizeof(lines[2]), "Scale    %.1f%% x %.1f%%", scaleX, scaleY);
    }

    std::snprintf(lines[3], sizeof(lines[3]), "Mode     %s", info.mode);

    float width = 0.0f;

    for(const char* line : lines)
    {
        width = (std::max)(width, ImGui::CalcTextSize(line).x);
    }

    const float padding = 6.0f;
    const float lineHeight = ImGui::GetTextLineHeightWithSpacing();
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(position, ImVec2(position.x + width + 2.0f * padding,
        position.y + 4.0f * lineHeight + 2.0f * padding - ImGui::GetStyle().ItemSpacing.y), IM_COL32(0, 0, 0, 150), 4.0f);

    for(int line = 0; line < 4; ++line)
    {
        drawList->AddText(ImVec2(position.x + padding, position.y + padding + line * lineHeight),
            IM_COL32(230, 230, 230, 255), lines[line]);
    }
}

void Editor::DrawSceneViewportToolbar(const EditorWorkspaceRect& toolbarRectangle, const EditorIcons& icons)
{
    if(toolbarRectangle.size.x <= 0.0f || toolbarRectangle.size.y <= 0.0f)
    {
        return;
    }

    ImGui::SetNextWindowPos(toolbarRectangle.position, ImGuiCond_Always);
    ImGui::SetNextWindowSize(toolbarRectangle.size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoScrollWithMouse;
    if(ImGui::Begin("Scene Viewport Toolbar", nullptr, flags))
    {
        EditorWorkspace::KeepCurrentWindowBehindFloatingUI();
        const char* overlaysLabel = "Overlays";
        const float buttonWidth = ImGui::CalcTextSize(overlaysLabel).x + ImGui::GetFrameHeight() +
            ImGui::GetStyle().FramePadding.x * 2.0f;
        const float overlaysPositionX = (std::max)(0.0f, toolbarRectangle.size.x - buttonWidth);
        // Draw Mode (Unity's scene view draw modes): sized for its longest entry, left of Overlays.
        float drawModeTextWidth = 0.0f;

        for(std::uint8_t mode = 0; mode < static_cast<std::uint8_t>(EditorViewMode::Count); ++mode)
        {
            drawModeTextWidth = (std::max)(drawModeTextWidth,
                ImGui::CalcTextSize(EditorViewModeName(static_cast<EditorViewMode>(mode))).x);
        }

        const float drawModeWidth = drawModeTextWidth + ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2.0f;
        const float drawModePositionX = (std::max)(0.0f, overlaysPositionX - ImGui::GetStyle().ItemSpacing.x - drawModeWidth);
        // Foliage wind: pauses the wind clock (plants, cloth and Threads hold their pose), left of Draw Mode.
        const char* windLabel = m_windPaused ? "Wind paused" : "Wind";
        const float windWidth = ImGui::CalcTextSize("Wind paused").x + ImGui::GetStyle().FramePadding.x * 2.0f;
        const float windPositionX = (std::max)(0.0f, drawModePositionX - ImGui::GetStyle().ItemSpacing.x - windWidth);

        DrawGamePlayControls(icons, toolbarRectangle.size.x * 0.5f);
        ImGui::SameLine();
        DrawGridSnapControls(windPositionX - ImGui::GetStyle().ItemSpacing.x);

        ImGui::SameLine();
        ImGui::SetCursorPosX(windPositionX);

        if(ImGui::Button(windLabel, ImVec2(windWidth, 0.0f)))
        {
            m_windPaused = !m_windPaused;
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(m_windPaused ? "Foliage wind is paused: plants, cloth and Threads hold still. Click to resume." :
                "Pause foliage wind (plants, cloth and Threads hold still; AIR is paused in the Air window)");
        }

        ImGui::SameLine();
        ImGui::SetCursorPosX(drawModePositionX);
        ImGui::SetNextItemWidth(drawModeWidth);

        if(ImGui::BeginCombo("##SceneDrawMode", EditorViewModeName(m_viewMode)))
        {
            for(std::uint8_t mode = 0; mode < static_cast<std::uint8_t>(EditorViewMode::Count); ++mode)
            {
                const EditorViewMode viewMode = static_cast<EditorViewMode>(mode);

                if(ImGui::Selectable(EditorViewModeName(viewMode), viewMode == m_viewMode))
                {
                    m_viewMode = viewMode;
                }
            }

            ImGui::EndCombo();
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Draw Mode: how the scene view draws (Game Play always draws Lit)");
        }

        ImGui::SameLine();
        ImGui::SetCursorPosX(overlaysPositionX);
        ImGui::SetNextItemWidth(buttonWidth);
        if(ImGui::BeginCombo("##SceneOverlays", overlaysLabel))
        {
            // This display preference stays editable while authored physics mutations are locked.
            ImGui::Checkbox("Physics Colliders", &m_showPhysicsColliders);
            ImGui::Checkbox("Camera Frusta", &m_showCameraFrusta);
            ImGui::Checkbox("Light Wireframes", &m_showLightWireframes);
            ImGui::Checkbox("Emitters", &m_showAirMotorWireframes);
            ImGui::Checkbox("Camera Icons", &m_showCameraIcons);
            ImGui::Checkbox("Light Icons", &m_showLightIcons);
            ImGui::Checkbox("Audio Icons", &m_showAudioIcons);
            ImGui::Checkbox("Matter Icons", &m_showMatterIcons);
            ImGui::Checkbox("Grid", &m_showViewportGrid);
            ImGui::Checkbox("Resolution Info", &m_showResolutionInfo);
            ImGui::Checkbox("Post Processing", &m_showViewportPostProcessing);
            if(ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Post processing in the scene view (Game Play always shows it)");
            }
            ImGui::EndCombo();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
}

namespace
{
    // Numeric snap-interval entry. Each valid keystroke applies immediately; an invalid draft
    // is reported while editing and reverted afterwards, so the applied value is never corrupted.
    void DrawSnapIntervalInput(const char* label, const char* inputID, float& draft, float& applied)
    {
        ImGui::TextUnformatted(label);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.0f);
        ImGui::InputFloat(inputID, &draft, 0.0f, 0.0f, "%.4g");
        const bool inputActive = ImGui::IsItemActive();

        if(ViewportGridSnap::IsValidInterval(draft))
        {
            applied = draft;
        }
        else if(inputActive)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "Interval must be finite and greater than zero.");
        }
        else
        {
            draft = applied;
        }
    }
}

void Editor::DrawGridSnapControls(float rightEdge)
{
    const ImGuiStyle& style = ImGui::GetStyle();
    const char* toggleLabel = "Snap##ViewportSnapToggle";
    const float toggleWidth = ImGui::CalcTextSize(toggleLabel, nullptr, true).x + style.FramePadding.x * 2.0f;
    const float dropdownWidth = ImGui::GetFrameHeight();
    ImGui::SetCursorPosX((std::max)(0.0f, rightEdge - toggleWidth - dropdownWidth));

    // One master toggle drives translation and rotation snapping. It borrows the theme's
    // pressed colors so the enabled state reads as held down.
    const bool snapWasEnabled = m_snapEnabled;

    if(snapWasEnabled)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, style.Colors[ImGuiCol_ButtonActive]);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, style.Colors[ImGuiCol_ButtonActive]);
    }

    if(ImGui::Button(toggleLabel))
    {
        m_snapEnabled = !m_snapEnabled;
    }

    if(snapWasEnabled)
    {
        ImGui::PopStyleColor(2);
    }

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Gizmo snapping %s (move %.4g map units, rotate %.4g degrees)",
            m_snapEnabled ? "on" : "off", m_translationSnapInterval, m_rotationSnapIntervalDegrees);
    }

    ImGui::SameLine(0.0f, 0.0f);
    ImGui::SetNextItemWidth(dropdownWidth);

    // Editing either interval never changes the master enabled state.
    if(ImGui::BeginCombo("##ViewportSnapSettings", nullptr, ImGuiComboFlags_NoPreview))
    {
        DrawSnapIntervalInput("Translation interval (map units)", "##TranslationSnapInterval",
            m_translationSnapIntervalDraft, m_translationSnapInterval);
        DrawSnapIntervalInput("Rotation interval (degrees)", "##RotationSnapInterval",
            m_rotationSnapIntervalDraft, m_rotationSnapIntervalDegrees);

        ImGui::Separator();
        ImGui::TextDisabled("Snap is %s. Applies to viewport gizmo drags only.", m_snapEnabled ? "on" : "off");
        ImGui::EndCombo();
    }
}

Vector3 Editor::SnapGizmoTranslation(const Vector3& dragStart, const Vector3& continuousPosition) const
{
    if(!m_snapEnabled || !ViewportGridSnap::IsValidInterval(m_translationSnapInterval))
    {
        return continuousPosition;
    }

    return ViewportGridSnap::SnapTranslation(dragStart, continuousPosition, m_translationSnapInterval);
}

void Editor::UpdateGizmoRotationDrag(bool gizmoUsing, const Matrix4& gizmoModel, const Vector3& authoredRotation)
{
    if(!gizmoUsing || m_gizmoMode != GizmoMode::Rotate)
    {
        m_gizmoRotationDrag.reset();
        return;
    }

    // gizmoModel is in ImGuizmo's transposed layout; the tracker uses Engine's convention.
    const Matrix4 continuousRotation = ViewportGridSnap::RotationFromModel(gizmoModel.Transpose());

    if(!m_gizmoWasUsing || !m_gizmoRotationDrag)
    {
        // authoredRotation is still the drag-start value on the gesture's first frame.
        m_gizmoRotationDrag.emplace();
        m_gizmoRotationDrag->startRotation = authoredRotation;
        m_gizmoRotationDrag->tracker.Begin(Matrix4::Rotation(authoredRotation), continuousRotation);
    }
    else
    {
        m_gizmoRotationDrag->tracker.Update(continuousRotation);
    }

    m_gizmoRotationDrag->continuousModel = gizmoModel;
}

ViewportPreferences Editor::GetViewportPreferences() const
{
    ViewportPreferences preferences;
    preferences.snapEnabled = m_snapEnabled;
    preferences.translationSnapInterval = m_translationSnapInterval;
    preferences.rotationSnapIntervalDegrees = m_rotationSnapIntervalDegrees;
    preferences.gridVisible = m_showViewportGrid;
    preferences.drawMode = m_viewMode;
    return preferences;
}

EditorWindowPreferences Editor::GetWindowPreferences() const
{
    EditorWindowPreferences preferences;
    preferences.skyWindowVisible = m_showSkyWindow;
    preferences.worldWindowVisible = m_showWorldWindow;
    return preferences;
}

void Editor::ApplyWindowPreferences(const EditorWindowPreferences& preferences)
{
    m_showSkyWindow = preferences.skyWindowVisible;
    m_showWorldWindow = preferences.worldWindowVisible;
}

void Editor::ApplyViewportPreferences(const ViewportPreferences& preferences)
{
    m_snapEnabled = preferences.snapEnabled;
    m_showViewportGrid = preferences.gridVisible;
    m_viewMode = preferences.drawMode < EditorViewMode::Count ? preferences.drawMode : EditorViewMode::Lit;

    if(ViewportGridSnap::IsValidInterval(preferences.translationSnapInterval))
    {
        m_translationSnapInterval = preferences.translationSnapInterval;
    }

    if(ViewportGridSnap::IsValidInterval(preferences.rotationSnapIntervalDegrees))
    {
        m_rotationSnapIntervalDegrees = preferences.rotationSnapIntervalDegrees;
    }

    m_translationSnapIntervalDraft = m_translationSnapInterval;
    m_rotationSnapIntervalDraft = m_rotationSnapIntervalDegrees;
}

EditorViewMode Editor::GetViewportViewMode() const
{
    return IsSceneEditingLocked() ? EditorViewMode::Lit : m_viewMode;
}

std::optional<float> Editor::GetViewportGridSpacing() const
{
    // The grid is an editing aid: hidden while Play/Pause simulates, restored on Stop. The
    // translation interval only ever holds a validated value, so invalid drafts keep the grid.
    if(!m_showViewportGrid || IsSceneEditingLocked())
    {
        return std::nullopt;
    }

    return m_translationSnapInterval;
}

bool Editor::IsRotationSnapActive() const
{
    return m_snapEnabled && ViewportGridSnap::IsValidInterval(m_rotationSnapIntervalDegrees);
}

Vector3 Editor::ResolveGizmoRotation(const Vector3& continuousRotationRadians) const
{
    if(!m_gizmoRotationDrag || !IsRotationSnapActive())
    {
        return continuousRotationRadians;
    }

    const auto& tracker = m_gizmoRotationDrag->tracker;

    // No snapped step yet: keep the authored start exactly rather than a re-decomposed copy.
    if(tracker.SnappedDeltaDegrees(m_rotationSnapIntervalDegrees) == 0.0)
    {
        return m_gizmoRotationDrag->startRotation;
    }

    return GroupTransform::Euler(tracker.SnappedRotation(m_rotationSnapIntervalDegrees));
}

void Editor::DrawSceneViewport(
    std::uint64_t sceneTextureHandle,
    unsigned int sceneWidth,
    unsigned int sceneHeight)
{
    m_viewportImage = {};
    m_viewportHovered = false;
    const auto& rectangle = m_workspace.GetSceneViewport();

    if(rectangle.size.x <= 0.0f || rectangle.size.y <= 0.0f)
    {
        return;
    }

    ImGui::SetNextWindowPos(rectangle.position, ImGuiCond_Always);
    ImGui::SetNextWindowSize(rectangle.size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing;

    if(ImGui::Begin("Scene Viewport", nullptr, flags))
    {
        EditorWorkspace::KeepCurrentWindowBehindFloatingUI();

        if(sceneTextureHandle != 0 && sceneWidth != 0 && sceneHeight != 0)
        {
            const ImVec2 framebufferScale = ImGui::GetIO().DisplayFramebufferScale;
            const ImVec2 logicalSize(static_cast<float>(sceneWidth) / framebufferScale.x,
                                     static_cast<float>(sceneHeight) / framebufferScale.y);
            m_viewportImage = FitSceneViewportImage(m_viewportContentRegion, logicalSize);
            const ImVec2 position = m_viewportImage.position;
            const ImVec2 size = m_viewportImage.size;
            // Toolbar pixels are outside this authoritative image rectangle. Popups and
            // other windows still block scene input through the existing hover policy.
            const ImVec2 mouse = ImGui::GetIO().MousePos;
            const bool inside = mouse.x >= position.x && mouse.y >= position.y &&
                mouse.x < position.x + size.x && mouse.y < position.y + size.y;
            m_viewportHovered = inside && !m_workspace.IsSplitterDragging() &&
                !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) &&
                !ImGui::IsAnyItemActive() && !ImGui::GetDragDropPayload() &&
                !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);

            ImGui::GetWindowDrawList()->AddImage(
                ImTextureRef(static_cast<ImTextureID>(sceneTextureHandle)),
                position,
                ImVec2(position.x + size.x, position.y + size.y));

            // M0c.4 Stage 4.3: the status centred over the viewport, with the preparation progress bar below it.
            if(!m_viewportPreparationStatus.empty())
            {
                ImDrawList* draw = ImGui::GetWindowDrawList();
                const ImVec2 textSize = ImGui::CalcTextSize(m_viewportPreparationStatus.c_str());
                const float barTop = position.y + size.y * 0.6f;
                const ImVec2 textPosition(position.x + (size.x - textSize.x) * 0.5f,
                    barTop - textSize.y - ImGui::GetTextLineHeight());
                draw->AddText(textPosition, IM_COL32(200, 210, 225, 255), m_viewportPreparationStatus.c_str());

                if(m_viewportPreparationProgress >= 0.0f)
                {
                    const float barWidth = size.x * 0.4f;
                    const float barHeight = (std::max)(4.0f, size.y / 120.0f);
                    const float barLeft = position.x + (size.x - barWidth) * 0.5f;
                    const float filled = barWidth * (std::min)(m_viewportPreparationProgress, 1.0f);
                    draw->AddRectFilled(ImVec2(barLeft, barTop), ImVec2(barLeft + barWidth, barTop + barHeight),
                        IM_COL32(31, 33, 38, 255));
                    draw->AddRectFilled(ImVec2(barLeft, barTop), ImVec2(barLeft + filled, barTop + barHeight),
                        IM_COL32(115, 148, 199, 255));
                }
            }

            if(!m_meshCreationStatus.empty())
            {
                ImGui::GetWindowDrawList()->AddText(ImVec2(position.x + 12.0f, position.y + 12.0f),
                    IM_COL32(240, 220, 170, 255), m_meshCreationStatus.c_str());
            }

            if(!m_sceneObjectDeletionStatus.empty())
            {
                const float offset = m_meshCreationStatus.empty() ? 0.0f : ImGui::GetTextLineHeightWithSpacing();
                ImGui::GetWindowDrawList()->AddText(ImVec2(position.x + 12.0f, position.y + 12.0f + offset),
                    IM_COL32(240, 220, 170, 255), m_sceneObjectDeletionStatus.c_str());
            }

            if(!m_sceneHistoryStatus.empty())
            {
                const int lines = static_cast<int>(!m_meshCreationStatus.empty()) +
                    static_cast<int>(!m_sceneObjectDeletionStatus.empty());
                ImGui::GetWindowDrawList()->AddText(ImVec2(position.x + 12.0f,
                    position.y + 12.0f + lines * ImGui::GetTextLineHeightWithSpacing()),
                    IM_COL32(240, 220, 170, 255), m_sceneHistoryStatus.c_str());
            }
            if(!m_materialDropStatus.empty())
            {
                ImGui::GetWindowDrawList()->AddText(ImVec2(position.x + 12.0f,
                    position.y + size.y - ImGui::GetTextLineHeightWithSpacing() - 12.0f),
                    IM_COL32(240, 220, 170, 255), m_materialDropStatus.c_str());
            }

            if(!m_gameMessage.empty())
            {
                // A refused Play (for example no Main Camera) stays visible until the next attempt.
                const float offset = m_materialDropStatus.empty() ? 1.0f : 2.0f;
                ImGui::GetWindowDrawList()->AddText(ImVec2(position.x + 12.0f,
                    position.y + size.y - offset * ImGui::GetTextLineHeightWithSpacing() - 12.0f),
                    IM_COL32(240, 220, 170, 255), m_gameMessage.c_str());
            }

            if(m_showResolutionInfo)
            {
                // Below any status lines at the top-left; drawn into this input-less window, so it never takes input.
                const int statusLines = static_cast<int>(!m_meshCreationStatus.empty()) +
                    static_cast<int>(!m_sceneObjectDeletionStatus.empty()) + static_cast<int>(!m_sceneHistoryStatus.empty());
                DrawResolutionInfo(ImVec2(position.x + 8.0f,
                    position.y + 8.0f + statusLines * ImGui::GetTextLineHeightWithSpacing()));
            }
        }
    }

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

const EditorWorkspaceRect& Editor::PrepareWorkspace(
    IDemoScene& demoScene,
    DemoSceneManager& sceneManager,
    DebugUI& debugUI)
{
    ViewportCameraInput::ReserveLeftButton(m_cameraLooking, m_panLeftHeld);
    DrawMainMenu(demoScene, sceneManager, debugUI);
    // Before the workspace's Update; here it also survives Engine's empty-viewport early return.
    m_backgroundTasksUI.Draw(m_backgroundTasks, BackgroundTasksUI::Clock::now());
    DrawLifecycleWindows(demoScene, debugUI);

    // Ctrl+S is application-wide even when an input owns keyboard focus, and saves whatever is in front: the level (the
    // same eligibility and persistence path as File -> Save Scene) only on the level tab; on an asset tab, that asset.
    if(ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S, false))
    {
        SaveFrontmost(demoScene);
    }

    HandleAssetTabInput();
    m_workspace.SetTabStripHeight(AssetEditorTabs::GetStripHeight());
    m_workspace.SetAssetMode(!m_assetTabs.IsLevelActive());
    m_workspace.Update();
    DrawAssetEditorTabStrip(sceneManager);
    const auto regions = CalculateSceneViewportRegions(m_workspace.GetSceneViewport(), ImGui::GetFrameHeight());
    m_viewportContentRegion = regions.imageArea;

    if(!m_workspace.IsAssetMode())
    {
        DrawSceneViewportToolbar(regions.toolbar, debugUI.GetEditorIcons());
    }

    return m_viewportContentRegion;
}

bool Editor::RenameSessionMatches(const IDemoScene& scene, const SceneHistorySession& session) const
{
    return m_historySession && session.epoch == m_historySession->epoch &&
        session.projectIdentity == m_historySession->projectIdentity &&
        session.scenePath == m_historySession->scenePath && session.sceneIdentity == m_historySession->sceneIdentity &&
        CanPreserveSceneHistory(scene, session.projectIdentity, session.epoch);
}

bool Editor::RenameIntentMatches(const IDemoScene& scene) const
{
    if(!m_renameIntent || !RenameSessionMatches(scene, m_renameIntent->session))
    {
        return false;
    }

    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    const auto& target = m_renameIntent->target;
    const auto current = owner ? owner->GetObjectMetadata(target.objectID) : std::nullopt;

    return current && current->runtimeIdentity == target.runtimeIdentity && current->sceneID == target.sceneID &&
        current->structureRevision == target.structureRevision && current->runtimeIndex == target.runtimeIndex &&
        current->name == target.name;
}

void Editor::CancelObjectRename()
{
    m_renameIntent.reset();
    m_renameStatus.clear();
    m_hierarchyPanel.CancelRename();
}

void Editor::QueueObjectRename(const IDemoScene& scene, const SceneObjectMetadata& target)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    if(!m_historySession || !SceneObjectDeletionMatches(scene, target) || m_materialAssignmentPending ||
        !RenameSessionMatches(scene, *m_historySession))
    {
        return;
    }

    RenameIntent intent{*m_historySession, target};
    m_hierarchyPanel.BeginRename(target.objectID, target.name);
    m_renameIntent = std::move(intent);

    m_renameStatus.clear();
    m_workspace.HierarchyVisible() = true;
}

void Editor::CommitObjectRename(IDemoScene& scene, std::string name)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    if(!RenameIntentMatches(scene) || HasPendingSceneHistoryOperation())
    {
        m_renameStatus = "Rename target belongs to a stale scene or pending operation.";
        return;
    }

    if(name == m_renameIntent->target.name)
    {
        m_renameStatus.clear();
        return;
    }

    if(!NormalizeSceneObjectName(name, &m_renameStatus))
    {
        return;
    }

    const auto& intent = *m_renameIntent;

    if(name == intent.target.name)
    {
        m_renameStatus.clear();
        return;
    }

    try
    {
        auto rename = std::make_unique<RenameObject>(RenameObject{
            intent.session, intent.target.objectID, intent.target.name, std::move(name)});
        size_t payloadBytes = sizeof(SceneHistoryEntry) + sizeof(RenameObject);
        payloadBytes += rename->objectID.capacity() + rename->before.capacity() + rename->after.capacity() + 3;
        payloadBytes += rename->session.sceneIdentity.capacity() + 1;
        payloadBytes += (rename->session.projectIdentity.native().capacity() +
            rename->session.scenePath.native().capacity() + 2) * sizeof(std::filesystem::path::value_type);

        if(payloadBytes > kSceneHistoryPayloadBytes)
        {
            m_renameStatus = "Rename exceeds the 4 MiB scene history payload limit.";
            return;
        }

        SceneHistoryEntry entry{std::move(rename), intent.session.epoch, payloadBytes};
        const auto& command = *std::get<std::unique_ptr<RenameObject>>(entry.command);
        m_sceneHistory.reserve(kSceneHistoryCapacity);
        auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

        if(!owner || !owner->RenameObject(intent.target, command.before, command.after, &m_renameStatus))
        {
            return;
        }

        // The document commit succeeded. Reserved, noexcept history publication follows.
        AppendSceneHistoryEntry(std::move(entry));
        m_renameStatus.clear();
    }
    catch(const std::exception& exception)
    {
        m_renameStatus = std::string("Rename could not be staged: ") + exception.what();
    }
}

void Editor::CommitObjectReorder(IDemoScene& scene, const HierarchyReorderRequest& request)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!owner || !m_historySession || !RenameSessionMatches(scene, *m_historySession) ||
        request.identity.sessionEpoch != m_historySession->epoch ||
        request.identity.runtimeIdentity != owner->GetRuntimeIdentity() ||
        request.identity.structureRevision != scene.GetScene().GetStructureRevision() ||
        HasPendingSceneHistoryOperation() || HasBlockingObjectCreation() || m_sceneOperationPending ||
        m_fileRequest || m_sceneObjectDeletionPending || m_sceneObjectDeletionRequest ||
        m_materialAssignmentRequest || m_meshCreationRequest || m_renameIntent || ImGui::GetIO().AppFocusLost)
    {
        m_reorderStatus = "Hierarchy drop rejected: scene identity or pending operations changed.";
        return;
    }

    try
    {
        // ECS phase 8 (incremental reorder): the move read from the retained Hierarchy rows (no whole orders); the record keeps
        // the move (8h) and the runtime applies it in place.
        const auto snapshot = owner->GetHierarchySnapshot(&m_reorderStatus);

        if(!snapshot)
        {
            return;
        }

        const auto& entries = snapshot->entries;
        const auto find = [&](const std::string& id)
        {
            return std::find_if(entries.begin(), entries.end(), [&](const SceneHierarchyEntry& entry) { return entry.objectID == id; });
        };
        const auto source = find(request.sourceID);
        const auto destination = find(request.destinationID);

        if(source == entries.end() || destination == entries.end())
        {
            m_reorderStatus = "Hierarchy drop target no longer exists.";
            return;
        }

        if(source == destination)
        {
            m_reorderStatus.clear();
            return;
        }

        // The object the source follows now, and the one it follows once dropped before or after the destination.
        const std::string followedBefore = source == entries.begin() ? std::string() : (source - 1)->objectID;
        std::string followedAfter;

        if(request.insertAfter)
        {
            followedAfter = destination->objectID;
        }
        else if(destination != entries.begin())
        {
            const auto previous = destination - 1;
            followedAfter = previous == source ? (source == entries.begin() ? std::string() : (source - 1)->objectID) :
                previous->objectID;
        }

        if(followedAfter == followedBefore)
        {
            m_reorderStatus.clear();
            return;
        }

        auto reorder = std::make_unique<ReorderObjects>();
        reorder->session = *m_historySession;
        reorder->objectID = request.sourceID;
        reorder->followedBefore = followedBefore;
        reorder->followedAfter = followedAfter;

        size_t payloadBytes = sizeof(SceneHistoryEntry) + sizeof(ReorderObjects);
        payloadBytes += reorder->objectID.capacity() + reorder->followedBefore.capacity() + reorder->followedAfter.capacity() + 3;

        payloadBytes += reorder->session.sceneIdentity.capacity() + 1;
        payloadBytes += (reorder->session.projectIdentity.native().capacity() +
            reorder->session.scenePath.native().capacity() + 2) * sizeof(std::filesystem::path::value_type);

        if(payloadBytes > kSceneHistoryPayloadBytes)
        {
            m_reorderStatus = "Hierarchy reorder exceeds the 4 MiB scene history payload limit.";
            return;
        }

        SceneHistoryEntry entry{std::move(reorder), m_historySession->epoch, payloadBytes};
        const SceneObjectOrderIdentity identity{std::string(owner->GetPersistentSceneID()),
            owner->GetRuntimeIdentity(), scene.GetScene().GetStructureRevision()};
        m_sceneHistory.reserve(kSceneHistoryCapacity);

        if(!owner->MoveObjectInOrder(identity, request.sourceID, followedBefore, followedAfter, &m_reorderStatus))
        {
            return;
        }

        AppendSceneHistoryEntry(std::move(entry));
        m_reorderStatus.clear();
    }
    catch(const std::exception& exception)
    {
        m_reorderStatus = std::string("Hierarchy reorder could not be staged: ") + exception.what();
    }
}

void Editor::DrawHierarchy(IDemoScene& demoScene, const std::string& activeSceneName)
{
    const auto& scene = demoScene.GetScene();
    // Shown only when no document snapshot is available; a valid snapshot carries the document's own name.
    SceneHierarchySnapshot fallback;
    fallback.sceneName = activeSceneName;

    // W5: a World lists its own entities first, then one folder node per Local Level holding that level's entities.
    if(const auto* composite = dynamic_cast<const FileBackedDemoScene*>(&demoScene); composite && composite->GetCompositeWorld())
    {
        fallback.sceneName = "World: " + composite->GetCompositeWorld()->worldName + "  (World entities at the top; each folder is a "
            "Local Level)";
    }
    std::string error;
    std::shared_ptr<const SceneHierarchySnapshot> retained;

    if(const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene))
    {
        // The retained snapshot: an unchanged scene reuses it without validating or copying anything.
        retained = owner->GetHierarchySnapshot(&error);
    }
    else
    {
        const auto& objects = scene.GetSlots();
        fallback.entries.reserve(objects.size());

        for(size_t index = 0; index < objects.size(); ++index)
        {
            fallback.entries.push_back({{}, "Object " + std::to_string(index), index});
        }
    }

    // ECS phase 6 (6c): the same snapshot patched in place from the revision shown: the panel and the icons are patched too.
    const bool patched = retained && retained == m_hierarchyView.snapshot && retained->revision != m_hierarchyView.revision &&
        retained->lastPatch.fromRevision == m_hierarchyView.revision;

    if(patched)
    {
        const std::uint64_t previous = m_hierarchyView.generation++;
        const bool iconsCurrent = m_hierarchyView.iconGeneration == previous;

        // When the panel cannot patch, its next update rebuilds the tree as for a new snapshot.
        m_hierarchyPanel.ApplySnapshotPatch(*retained, previous, m_hierarchyView.generation);

        // Appended objects' icons; removed slots keep a stale icon until reused (no entry shows them).
        if(const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene); iconsCurrent && owner &&
            owner->m_runtime->GetFileScene().HasDocument())
        {
            // ECS phase 8: each inserted object's entity (no whole live document for a few rows).
            for(const std::size_t position : retained->lastPatch.insertedPositions)
            {
                if(position >= retained->entries.size())
                {
                    continue;
                }

                const auto& entry = retained->entries[position];
                const auto object = entry.runtimeIndex ?
                    owner->m_runtime->ExtractAuthoredObject(owner->m_runtime->GetSlotEntity(*entry.runtimeIndex)) : std::nullopt;

                if(object)
                {
                    if(m_hierarchyView.icons.size() <= *entry.runtimeIndex)
                    {
                        m_hierarchyView.icons.resize(*entry.runtimeIndex + 1, EditorIcon::Box);
                    }

                    m_hierarchyView.icons[*entry.runtimeIndex] = SceneObjectIcon(object->camera.has_value(),
                        object->light ? &*object->light : nullptr);
                }
            }

            m_hierarchyView.iconGeneration = m_hierarchyView.generation;
        }
    }
    else if(!retained || retained != m_hierarchyView.snapshot || retained->revision != m_hierarchyView.revision)
    {
        m_hierarchyView.icons.clear();
        m_hierarchyView.snapshot = retained;
        ++m_hierarchyView.generation;
    }

    m_hierarchyView.revision = retained ? retained->revision : 0;

    const SceneHierarchySnapshot& snapshot = retained ? *retained : fallback;
    const std::optional<size_t> selected = m_selectedObject == InvalidObjectSelection ?
        std::nullopt : std::optional<size_t>{m_selectedObject};
    // A fallback list is rebuilt every frame, so the panel compares it rather than trusting a generation.
    m_hierarchyPanel.SetSnapshotGeneration(retained ? m_hierarchyView.generation : 0);
    m_hierarchyPanel.ObserveSelection(snapshot, selected, m_historyEpoch, scene.GetIdentity());

    if(!m_workspace.HierarchyShown())
    {
        CancelObjectRename();
        return;
    }

    const bool blocked = m_sceneOperationPending || m_fileRequest || m_materialLeaveAction != MaterialLeaveAction::None ||
        HasPendingSceneHistoryOperation() || m_sceneObjectDeletionPending || m_sceneObjectDeletionRequest ||
        m_materialAssignmentPending || m_materialAssignmentRequest || m_gizmoWasUsing ||
        m_workspace.IsSplitterDragging() || ImGuizmo::IsUsing() || m_transformFieldEditing;

    if(m_renameIntent && (IsSceneEditingLocked() || blocked || HasUnsavedAssetEdits() || !RenameIntentMatches(demoScene)))
    {
        CancelObjectRename();
    }

    if(error.empty())
    {
        error = m_renameStatus.empty() ? m_reorderStatus : m_renameStatus;
    }

    const auto* fileScene = dynamic_cast<const FileBackedDemoScene*>(&demoScene);
    const bool allowReorder = !IsSceneEditingLocked() && !blocked && fileScene && m_historySession &&
        RenameSessionMatches(demoScene, *m_historySession) && !HasUnsavedAssetEdits() &&
        !m_renameIntent && !ImGui::GetIO().AppFocusLost &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    const HierarchyDragIdentity dragIdentity{m_historyEpoch,
        fileScene ? fileScene->GetRuntimeIdentity() : 0, scene.GetStructureRevision(),
        fileScene ? fileScene->m_runtime->GetHierarchyRevision() : 0};

    ImGui::BeginDisabled(blocked);
    const CompositeWorld* iconComposite = fileScene ? fileScene->GetCompositeWorld() : nullptr;

    // Icons depend on each object's Camera and Light components and on the composite's level roots. A component edit produces a
    // new snapshot, so the map is rebuilt only with a new snapshot or a different composite World. Keys view the retained
    // snapshot's identifiers, which live as long as the map.
    if(m_hierarchyView.iconGeneration != m_hierarchyView.generation || m_hierarchyView.iconComposite != iconComposite)
    {
        m_hierarchyView.icons.clear();
        m_hierarchyView.iconGeneration = m_hierarchyView.generation;
        m_hierarchyView.iconComposite = iconComposite;

        if(retained && fileScene && fileScene->m_runtime->GetFileScene().HasDocument())
        {
            // ECS phase 8: each slot's entity (its Camera and Light), not a whole live document.
            const SceneEcsShadow* iconShadow = fileScene->m_runtime->GetEcsShadow();
            m_hierarchyView.icons.assign(scene.GetSlots().Count(), EditorIcon::Box);

            // Icons are kept by runtime slot.
            for(std::size_t position = 0; iconShadow && position < retained->entries.size(); ++position)
            {
                const auto& entry = retained->entries[position];
                const Ecs::Entity entity = entry.runtimeIndex ? fileScene->m_runtime->GetSlotEntity(*entry.runtimeIndex) : Ecs::NullEntity;

                if(entity != Ecs::NullEntity && *entry.runtimeIndex < m_hierarchyView.icons.size())
                {
                    m_hierarchyView.icons[*entry.runtimeIndex] = SceneObjectIcon(iconShadow->Registry().Has<CameraComponent>(entity),
                        iconShadow->Registry().TryGet<LightComponent>(entity));
                }
            }

            if(iconComposite)
            {
                for(const auto& level : iconComposite->levels)
                {
                    const auto slot = fileScene->m_runtime->GetObjectMapping().idToRuntimeIndex.find(level.id);

                    if(slot != fileScene->m_runtime->GetObjectMapping().idToRuntimeIndex.end() &&
                        slot->second < m_hierarchyView.icons.size())
                    {
                        m_hierarchyView.icons[slot->second] = EditorIcon::Folder;
                    }
                }
            }
        }
    }

    const auto& objectIcons = m_hierarchyView.icons;

    // W5 refinement: Local Level rows carry their editing-mode toggle.
    if(iconComposite)
    {
        m_hierarchyPanel.SetLevelEditModeQuery([this, iconComposite](std::string_view id) -> std::optional<bool>
        {
            const bool isLevel = std::ranges::any_of(iconComposite->levels, [&](const CompositeWorld::Level& level)
            {
                return level.id == id;
            });

            return isLevel ? std::optional<bool>(IsLevelEditMode(id)) : std::nullopt;
        });
    }
    else
    {
        m_hierarchyPanel.SetLevelEditModeQuery({});
    }

    const auto clicked = m_hierarchyPanel.Draw(m_workspace.GetHierarchy(), snapshot, selected, scene.GetIdentity(), error,
        dragIdentity, allowReorder,
        !IsSceneEditingLocked() && !blocked && fileScene && !fileScene->IsArchiveActivation() &&
        m_historySession && RenameSessionMatches(demoScene,*m_historySession) &&
        !HasUnsavedAssetEdits() && !m_renameIntent, SortedSelection(),
        [&](const HierarchyDropRequest& request, std::string& reason)
        {
            SceneHierarchyEdit preview;
            const bool prepared = PrepareHierarchyDrop(demoScene, request, preview, reason);
            const CompositeWorld* composite = fileScene ? fileScene->GetCompositeWorld() : nullptr;

            // W5: the same ownership rules the runtime applies on commit, shown while dragging.
            if(prepared && composite && !ValidateCompositeEdit(*composite, preview.after, reason))
            {
                return false;
            }

            return prepared;
        }, [&](const SceneHierarchyEntry& entry)
        {
            return entry.runtimeIndex && *entry.runtimeIndex < objectIcons.size() ? objectIcons[*entry.runtimeIndex] :
                EditorIcon::Box;
        }, [this](std::string_view id)
        {
            return ReflectionBakeWarning(id);
        });
    ImGui::EndDisabled();

    if(const auto toggled = m_hierarchyPanel.TakeLevelModeToggle())
    {
        SetLevelEditMode(demoScene, *toggled, !IsLevelEditMode(*toggled));
    }

    // A Ctrl+right-click Create pick carries the surface hit; it applies to the request that pick made, this frame only.
    const auto placement = std::exchange(m_pendingCreatePlacement, std::nullopt);

    if(auto primitive=m_hierarchyPanel.TakePrimitiveRequest())
    {
        if(!IsSceneEditingLocked() && !blocked && fileScene && !fileScene->IsArchiveActivation() &&
            m_historySession && RenameSessionMatches(demoScene,*m_historySession) && !HasBlockingObjectCreation())
            m_primitiveCreationRequest=PrimitiveCreationRequest{*primitive,fileScene->GetRuntimeIdentity(),m_historyEpoch,placement};
    }

    // Same eligibility as primitive creation; Engine re-checks everything before staging.
    if(m_hierarchyPanel.TakeEmptyObjectRequest())
    {
        const bool canCreate = !IsSceneEditingLocked() && !blocked && fileScene && !fileScene->IsArchiveActivation() &&
            m_historySession && RenameSessionMatches(demoScene, *m_historySession) && !HasBlockingObjectCreation();

        if(canCreate)
        {
            m_emptyObjectCreationRequest = EmptyObjectCreationRequest{fileScene->GetRuntimeIdentity(), m_historyEpoch, placement};
        }
    }

    if(m_hierarchyPanel.TakeCameraObjectRequest())
    {
        const bool canCreate = !IsSceneEditingLocked() && !blocked && fileScene && !fileScene->IsArchiveActivation() &&
            m_historySession && RenameSessionMatches(demoScene, *m_historySession) && !HasBlockingObjectCreation();

        if(canCreate)
        {
            m_cameraObjectCreationRequest = CameraObjectCreationRequest{fileScene->GetRuntimeIdentity(), m_historyEpoch, placement};
        }
    }

    if(const auto lightType = m_hierarchyPanel.TakeLightObjectRequest())
    {
        const bool canCreate = !IsSceneEditingLocked() && !blocked && fileScene && !fileScene->IsArchiveActivation() &&
            m_historySession && RenameSessionMatches(demoScene, *m_historySession) && !HasBlockingObjectCreation();

        if(canCreate)
        {
            m_lightObjectCreationRequest =
                LightObjectCreationRequest{*lightType, fileScene->GetRuntimeIdentity(), m_historyEpoch, placement};
        }
    }

    // Decal phase P0: "+ > Decal" arms the placement tool with a default decal; the click on a surface creates it.
    if(m_hierarchyPanel.TakeDecalObjectRequest())
    {
        const bool canCreate = !IsSceneEditingLocked() && !blocked && fileScene && !fileScene->IsArchiveActivation() &&
            m_historySession && RenameSessionMatches(demoScene, *m_historySession) && !HasBlockingObjectCreation();

        if(canCreate)
        {
            ArmDecalPlacement(DecalComponent{});
        }
    }

    if(m_hierarchyPanel.TakeProbeVolumeObjectRequest())
    {
        const bool canCreate = !IsSceneEditingLocked() && !blocked && fileScene && !fileScene->IsArchiveActivation() &&
            m_historySession && RenameSessionMatches(demoScene, *m_historySession) && !HasBlockingObjectCreation();

        if(canCreate)
        {
            m_probeVolumeObjectCreationRequest =
                ProbeVolumeObjectCreationRequest{fileScene->GetRuntimeIdentity(), m_historyEpoch, placement};
        }
    }

    if(auto drop = m_hierarchyPanel.TakeDropRequest())
    {
        if(allowReorder)
        {
            try
            {
                if(SubmitHierarchyDrop(demoScene, *drop, m_reorderStatus))
                {
                    m_reorderStatus.clear();
                }
            }
            catch(const std::exception& exception)
            {
                m_reorderStatus = exception.what();
            }
        }
    }

    if(auto objectID = m_hierarchyPanel.TakeContextRequest())
    {
        const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene);
        const auto target = owner ? owner->GetObjectMetadata(*objectID) : std::nullopt;

        if(!IsSceneEditingLocked() && !blocked && target)
        {
            OpenSceneObjectContext(demoScene, *target);
        }
    }

    if(auto name = m_hierarchyPanel.TakeRenameCommit())
    {
        if(!IsSceneEditingLocked() && !blocked)
        {
            CommitObjectRename(demoScene, std::move(*name));
        }
    }

    if(m_renameIntent && !m_hierarchyPanel.IsRenaming())
    {
        m_renameIntent.reset();
    }

    if(!blocked && clicked && *clicked < scene.GetSlots().Count())
    {
        const auto& io = ImGui::GetIO();
        const bool toggleSelectionMembership = io.KeyShift || io.KeyCtrl;
        SelectSceneObject(demoScene, *clicked, toggleSelectionMembership);
        m_objectInspectionRequested = true;
    }
}

void Editor::ActivateObjectInspection(
    IDemoScene& demoScene, const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    DismissAddComponentPopup();
    DismissTriggerManagementPopup();
    DismissControllerManagementPopup();
    DismissCameraManagementPopup();
    DismissLightManagementPopup();
    DismissScriptManagementPopup();
    DismissAudioManagementPopup();
    m_objectInspectionIdentity.reset();
    m_transformEditStatus.clear();
    m_physicsInspection.reset();
    m_triggerInspection.reset();
    m_controllerInspection.reset();
    m_cameraInspection.reset();
    m_lightInspection.reset();
    m_airMotorInspection.reset();
    m_mistEmitterInspection.reset();
    m_scriptInspection.reset();
    m_inspectorTarget = InspectorTarget::None;
    m_inspectorPanel.LoadSelection({}, paths, registry);
    const auto& scene = static_cast<const IDemoScene&>(demoScene).GetScene();

    if(m_selectedObject >= scene.GetSlots().Count())
    {
        return;
    }

    ObjectInspectionIdentity identity{scene.GetIdentity(), scene.GetStructureRevision()};

    if(const auto* fileScene = dynamic_cast<const FileBackedDemoScene*>(&demoScene))
    {
        const auto metadata = SelectedObjectMetadata(*fileScene);

        if(!metadata)
        {
            return;
        }

        identity.runtimeIdentity = metadata->runtimeIdentity;
        identity.objectID = metadata->objectID;
        identity.sceneID = metadata->sceneID;
    }

    m_objectInspectionIdentity = std::move(identity);
    m_inspectorTarget = InspectorTarget::SceneObject;
}

std::optional<SceneObjectInspectorView> Editor::ResolveObjectInspection(
    const IDemoScene& demoScene, const ProjectPaths& paths, const ProjectAssetRegistry& registry) const
{
    const auto& scene = demoScene.GetScene();
    const auto& objects = scene.GetSlots();

    if(!m_objectInspectionIdentity || m_objectInspectionIdentity->scene != scene.GetIdentity() ||
       m_objectInspectionIdentity->revision != scene.GetStructureRevision() || m_selectedObject >= objects.size())
    {
        return std::nullopt;
    }

    const auto& object = objects[m_selectedObject];
    SceneObjectInspectorView view{"Object " + std::to_string(m_selectedObject), object.GetLocalTransform(),
        object.GetMesh() ? "Runtime mesh (document reference unavailable)" : "No mesh",
        "Runtime material (document reference unavailable)"};
    const auto* fileScene = dynamic_cast<const FileBackedDemoScene*>(&demoScene);

    if(const Mesh* mesh = object.GetMesh())
    {
        view.levelTriangles.push_back(mesh->GetIndexCount() / 3);

        for(std::size_t level = 0; level < mesh->GetLevelCount(); ++level)
        {
            view.levelTriangles.push_back(mesh->GetLevel(level).GetIndexCount() / 3);
        }

        view.drawnLevel = m_materialDropRenderer ? m_materialDropRenderer->GetDrawnMeshLevel(*mesh, m_selectedObject) : 0;

        for(const auto& slot : mesh->GetMetadata().materialSlots)
        {
            view.materialSlots.push_back({slot.id, slot.name, "Runtime material", {}, false,
                object.GetSlotMaterial(slot.id) != nullptr});
        }
    }

    if(!fileScene)
    {
        if(m_selectedObjects.size() > 1)
            view.name += " (active; " + std::to_string(m_selectedObjects.size()) + " selected)";
        return view;
    }

    EditorPhaseTiming::Scope metadataPhase(PhaseTiming(), EditorPhaseTiming::Phase::ObjectViewMetadata);
    const auto metadata = SelectedObjectMetadata(*fileScene);
    metadataPhase.End();

    if(!metadata || metadata->runtimeIdentity != m_objectInspectionIdentity->runtimeIdentity ||
       metadata->structureRevision != m_objectInspectionIdentity->revision ||
       metadata->objectID != m_objectInspectionIdentity->objectID || metadata->sceneID != m_objectInspectionIdentity->sceneID)
    {
        return std::nullopt;
    }

    const auto label = [&](const std::string& reference, AssetType type) -> std::string
    {
        if(reference.empty())
        {
            return type == AssetType::Mesh ? "No mesh" : "Default Material";
        }

        if(reference == "builtin:sphere" && type == AssetType::Mesh)
        {
            return "Sphere";
        }

        if(reference == "builtin:triangle" && type == AssetType::Mesh)
        {
            return "Triangle";
        }

        if(reference == "builtin:plane" && type == AssetType::Mesh)
        {
            return "Plane";
        }

        if(reference == "builtin:default" && type == AssetType::Material)
        {
            return "Default Material";
        }

        const auto id = AssetID::ParseReference(reference);
        const auto* record = id ? registry.Find(*id) : nullptr;

        if(!record || record->type != type)
        {
            return type == AssetType::Mesh ? "Unavailable mesh reference" : "Unavailable material reference";
        }

        // The view is rebuilt every frame; the cache keeps the file checks to one per asset per interval.
        const auto path = record->relativePath.generic_string();

        if(record->missing)
        {
            // Assets in any folder (D4): the reference is kept; it reconnects when the file comes back.
            return "Missing: " + path;
        }

        return m_assetAvailability.Find(paths, registry, *id) == AssetAvailability::Available ?
            record->relativePath.stem().generic_string() : "Unavailable: " + path;
    };

    view.metadata = metadata;
    view.name = metadata->name;
    if(m_selectedObjects.size() > 1)
    {
        view.name += " (active; " + std::to_string(m_selectedObjects.size()) + " selected)";
    }
    EditorPhaseTiming::Scope assetLabelsPhase(PhaseTiming(), EditorPhaseTiming::Phase::ObjectViewAssetLabels);
    view.mesh = label(metadata->meshReference, AssetType::Mesh);
    view.material = label(metadata->materialReference, AssetType::Material);
    assetLabelsPhase.End();
    view.meshReference = metadata->meshReference;
    view.meshResidency = metadata->GetMeshResidency(object);
    view.materialSlotMetadataAvailable = object.GetMesh() != nullptr;

    if (!object.GetMesh() && !metadata->meshReference.empty())
    {
        if (const auto* slots = fileScene->GetPendingSlotMetadata(metadata->meshReference))
        {
            view.materialSlotMetadataAvailable = true;

            for (const auto& slot : slots->materialSlots)
            {
                view.materialSlots.push_back({slot.id, slot.name, "Pending material", {}, false,
                    object.GetSlotMaterial(slot.id) != nullptr});
            }
        }
    }


    EditorPhaseTiming::Scope slotLabelsPhase(PhaseTiming(), EditorPhaseTiming::Phase::ObjectViewSlotLabels);

    for(auto& slot : view.materialSlots)
    {
        const auto binding = metadata->materialSlotBindings.find(slot.id);
        slot.explicitBinding = binding != metadata->materialSlotBindings.end();
        slot.materialReference = slot.explicitBinding ? binding->second : metadata->materialReference;
        slot.materialName = label(slot.materialReference, AssetType::Material);
    }

    slotLabelsPhase.End();
    return view;
}

void Editor::Draw(
    IDemoScene& demoScene,
    DemoSceneManager& sceneManager,
    DebugUI& debugUI,
    std::uint64_t sceneTextureHandle,
    unsigned int sceneWidth,
    unsigned int sceneHeight,
    float deltaTime,
    const ProjectPaths& projectPaths,
    const ProjectAssetRegistry& assetRegistry,
    const std::optional<MaterialPreviewImage>& materialPreview)
{
    // Diagnostics only: the phases below end at the next phase's start; Draw ends when the function returns.
    if(m_phaseTimingEnabled)
    {
        m_phaseTiming = {};
    }

    EditorPhaseTiming::Scope drawPhase(PhaseTiming(), EditorPhaseTiming::Phase::Draw);
    EditorPhaseTiming::Scope selectionPhase(PhaseTiming(), EditorPhaseTiming::Phase::Selection);

    m_hierarchyPanel.SetIcons(debugUI.GetEditorIcons());
    m_assetBrowser.SetIcons(debugUI.GetEditorIcons());
    m_assetBrowser.SetSceneMembership(&m_sceneMembership);
    m_inspectorPanel.SetIcons(debugUI.GetEditorIcons());
    m_assetAvailability.BeginFrame();
    m_inspectorPanel.SetAssetAvailability(&m_assetAvailability);
    UpdateAssetEditorTabs(projectPaths, assetRegistry, debugUI.GetEditorIcons());
    Scene& scene = demoScene.GetScene();
    const std::string activeSceneName(sceneManager.GetActiveSceneName());
    const auto* dragScene = dynamic_cast<const FileBackedDemoScene*>(&demoScene);
    const auto dragRuntimeIdentity = dragScene ? dragScene->GetRuntimeIdentity() : 0;

    if(dragRuntimeIdentity != m_meshDragRuntimeIdentity)
    {
        m_assetBrowser.InvalidateMeshDragIdentity();
        m_meshDragRuntimeIdentity = dragRuntimeIdentity;
    }

    UpdateSceneHistorySession(demoScene, projectPaths, activeSceneName);

    const uint64_t structureRevision = scene.GetStructureRevision();

    if (m_selectionSceneName != activeSceneName || m_selectionStructureRevision != structureRevision ||
        m_selectionScene != scene.GetIdentity() || m_selectionRuntimeIdentity != dragRuntimeIdentity)
    {
        ResetTransformGestures();

        const bool preserveIDs = m_selectionScene == scene.GetIdentity() && m_selectionSceneName == activeSceneName &&
            m_selectionRuntimeIdentity == dragRuntimeIdentity && dragScene;
        if(!preserveIDs)
        {
            m_orderedSelection.clear();
            m_selectedObjects.clear();
            m_selectedObject = InvalidObjectSelection;
        }
        m_objectInspectionRequested = true;
        m_selectionSceneName = activeSceneName;
        m_selectionStructureRevision = structureRevision;

        m_selectionScene = scene.GetIdentity();
        m_selectionRuntimeIdentity = dragRuntimeIdentity;
    }

    const Scene& constScene = scene;
    const auto& objects = constScene.GetSlots();

    if (m_selectedObject >= objects.size())
    {
        m_selectedObject = InvalidObjectSelection;
    }

    RefreshSceneSelection(demoScene);
    selectionPhase.End();
    EditorPhaseTiming::Scope hierarchyPhase(PhaseTiming(), EditorPhaseTiming::Phase::Hierarchy);
    DrawHierarchy(demoScene, activeSceneName);
    if(m_selectionStructureRevision != scene.GetStructureRevision())
    {
        ResetTransformGestures();
        m_selectionStructureRevision = scene.GetStructureRevision();
        RefreshSceneSelection(demoScene);
        m_objectInspectionRequested = true;
    }

    hierarchyPhase.End();
    EditorPhaseTiming::Scope assetBrowserPhase(PhaseTiming(), EditorPhaseTiming::Phase::AssetBrowser);
    (void)debugUI;
    m_assetBrowser.SetPhaseTiming(PhaseTiming());
    {
        EditorPhaseTiming::Scope projectPhase(PhaseTiming(), EditorPhaseTiming::Phase::AssetBrowserProject);
        m_assetBrowser.SetThumbnailProject(projectPaths, assetRegistry);
    }
    ImGui::BeginDisabled(IsSceneEditingLocked() || m_materialLeaveAction != MaterialLeaveAction::None || m_sceneOperationPending);

    if(m_workspace.AssetBrowserVisible())
    {
        m_assetBrowser.Draw(m_workspace.GetAssetBrowser(), m_activeProject,
            dynamic_cast<const FileBackedDemoScene*>(&demoScene));
    }
    else
    {
        m_assetBrowser.PauseMaterialThumbnails();
    }

    ImGui::EndDisabled();
    assetBrowserPhase.End();
    EditorPhaseTiming::Scope inspectionPhase(PhaseTiming(), EditorPhaseTiming::Phase::Inspection);

    if(const auto scenePath = m_assetBrowser.TakeSceneOpenRequest())
    {
        QueueFileRequest(FileRequest{FileRequestType::Load, *scenePath});
    }

    const bool assetSelectionIntent = m_assetBrowser.TakeSelectionIntent();

    const bool textureSetChanged = m_assetBrowser.GetSelectionRevision() != m_inspectedSelectionRevision;
    const bool assetTargetChanged = m_inspectorTarget != InspectorTarget::Asset ||
        m_assetBrowser.GetSelection() != m_inspectedAssetSelection || textureSetChanged;

    if(!m_fileRequest && !m_sceneOperationPending && m_materialLeaveAction == MaterialLeaveAction::None && assetTargetChanged &&
       (assetSelectionIntent || (m_inspectorTarget == InspectorTarget::Asset &&
        m_assetBrowser.GetSelection() != m_inspectedAssetSelection)))
    {
        if(m_inspectorPanel.HasUnsavedChanges())
        {
            m_pendingAssetSelection = m_assetBrowser.GetSelection();
            m_materialLeaveAction = MaterialLeaveAction::Selection;
        }
        else
        {
            m_inspectedAssetSelection = m_assetBrowser.GetSelection();
            m_inspectedSelectionRevision = m_assetBrowser.GetSelectionRevision();
            m_inspectorPanel.LoadSelection(m_inspectedAssetSelection, projectPaths, assetRegistry,
                m_assetBrowser.GetAdditionalTextureSelection());
            m_inspectorTarget = m_inspectedAssetSelection.empty() ? InspectorTarget::None : InspectorTarget::Asset;
            m_objectInspectionIdentity.reset();
        }

        m_objectInspectionRequested = false;
    }

    if(m_objectInspectionRequested && m_materialLeaveAction == MaterialLeaveAction::None)
    {
        m_objectInspectionRequested = false;

        if(m_inspectorPanel.HasUnsavedChanges())
        {
            m_materialLeaveAction = MaterialLeaveAction::ObjectSelection;
        }
        else
        {
            EditorPhaseTiming::Scope activationPhase(PhaseTiming(), EditorPhaseTiming::Phase::InspectionActivation);
            ActivateObjectInspection(demoScene, projectPaths, assetRegistry);
        }
    }

    EditorPhaseTiming::Scope objectViewPhase(PhaseTiming(), EditorPhaseTiming::Phase::InspectionObjectView);
    const auto objectView = m_inspectorTarget == InspectorTarget::SceneObject ?
        ResolveObjectInspection(demoScene, projectPaths, assetRegistry) : std::nullopt;
    objectViewPhase.End();

    if(m_inspectorTarget == InspectorTarget::SceneObject && !objectView)
    {
        m_inspectorTarget = InspectorTarget::None;
        m_objectInspectionIdentity.reset();
    }

    // A disappearing control may never receive IsItemDeactivatedAfterEdit. Finalize
    // against its original object, never against the newly selected object.
    if(m_transformFieldEditing && (m_transformFieldUndoObject != m_selectedObject ||
       m_transformFieldScene != scene.GetIdentity() || m_transformFieldRevision != scene.GetStructureRevision() ||
       !objectView || !m_workspace.InspectorShown() || m_materialLeaveAction != MaterialLeaveAction::None ||
       m_sceneOperationPending))
    {
        FinishTransformFieldEdit(demoScene);
    }

    const bool disableInspector = IsSceneEditingLocked() || m_materialLeaveAction != MaterialLeaveAction::None || m_sceneOperationPending ||
        m_pendingMaterialBinding.has_value();

    ValidateAddComponentPopup(demoScene);
    ValidateTriggerManagementPopup(demoScene);
    ValidateControllerManagementPopup(demoScene);

    // This ImGui version's color picker restores alpha whenever a disabled scope exists,
    // including BeginDisabled(false), whose alpha backup may never have been initialized.
    if(disableInspector)
    {
        ImGui::BeginDisabled();
    }

    if(m_materialAssignmentSelection && (!objectView || !objectView->metadata ||
       objectView->metadata->runtimeIdentity != m_materialAssignmentSelection->runtimeIdentity ||
       objectView->metadata->objectID != m_materialAssignmentSelection->objectID ||
       objectView->metadata->structureRevision != m_materialAssignmentSelection->structureRevision))
    {
        m_materialAssignmentStatus.clear();
    }

    if(objectView || !m_workspace.InspectorShown() || disableInspector)
    {
        m_inspectorPanel.DismissTexturePicker();
    }

    inspectionPhase.End();
    EditorPhaseTiming::Scope inspectorPhase(PhaseTiming(), EditorPhaseTiming::Phase::Inspector);

    if(m_workspace.InspectorShown())
    {
        if(objectView)
        {
            // The controller section re-offers its object to the drive toggle every frame.
            m_characterDriveCandidate.reset();
            m_inspectorPanel.DrawSceneObject(m_workspace.GetInspector(), *objectView, [this, &demoScene]()
            {
                EditorPhaseTiming::Scope transformPhase(PhaseTiming(), EditorPhaseTiming::Phase::InspectorTransform);
                DrawSelectedObjectTransformControls(demoScene);
            }, projectPaths, assetRegistry, m_materialAssignmentPending, m_materialAssignmentStatus,
            [this, &demoScene, &projectPaths, &assetRegistry, &objectView]()
            {
                EditorPhaseTiming::Scope componentsPhase(PhaseTiming(), EditorPhaseTiming::Phase::InspectorComponents);
                {
                    EditorPhaseTiming::Scope phase(PhaseTiming(), EditorPhaseTiming::Phase::ComponentPhysics);
                    DrawObjectPhysicsControls(demoScene);
                }
                {
                    EditorPhaseTiming::Scope phase(PhaseTiming(), EditorPhaseTiming::Phase::ComponentTriggerColliders);
                    DrawObjectTriggerColliderControls(demoScene);
                }
                {
                    EditorPhaseTiming::Scope phase(PhaseTiming(), EditorPhaseTiming::Phase::ComponentCharacterController);
                    DrawObjectCharacterControllerControls(demoScene);
                }
                {
                    EditorPhaseTiming::Scope phase(PhaseTiming(), EditorPhaseTiming::Phase::ComponentCamera);
                    DrawObjectCameraControls(demoScene);
                }
                {
                    EditorPhaseTiming::Scope phase(PhaseTiming(), EditorPhaseTiming::Phase::ComponentLight);
                    DrawObjectLightControls(demoScene);
                }
                DrawObjectAirMotorControls(demoScene);
                DrawObjectMistEmitterControls(demoScene, assetRegistry);
                DrawObjectScriptControls(demoScene, projectPaths, assetRegistry);
                DrawObjectAudioControls(demoScene);
                DrawObjectAcousticControls(demoScene, projectPaths, assetRegistry);
                DrawObjectVoxelControls(demoScene);
                DrawObjectProbeVolumeControls(demoScene, projectPaths, assetRegistry);
                DrawObjectThreadSetControls(demoScene);
                DrawObjectStreamingControls(demoScene, assetRegistry);
                DrawObjectDecalControls(demoScene, projectPaths, assetRegistry);
                DrawObjectMatterControls(demoScene, assetRegistry);
                DrawObjectPostVolumeControls(demoScene);
                DrawObjectRenderOptionsControls(demoScene);
                DrawObjectSurfaceUVControls(demoScene, assetRegistry, *objectView);
                DrawSelectedLevelStreaming(demoScene);
                {
                    EditorPhaseTiming::Scope phase(PhaseTiming(), EditorPhaseTiming::Phase::ComponentAdd);
                    DrawAddComponentControls(demoScene);
                }
            });

            if(!m_materialAssignmentPending && !m_inspectorPanel.GetSlotPickerStatus().empty())
            {
                m_materialAssignmentSelection = objectView->metadata;
                m_materialAssignmentStatus = m_inspectorPanel.GetSlotPickerStatus();
            }

            if(auto request = m_inspectorPanel.TakeSlotAssignmentRequest())
            {
                m_materialAssignmentSelection = request->selection;
                m_materialAssignmentSlotID = request->slotID;
                m_materialAssignmentRequest = MaterialAssignmentRequest{
                    request->selection, {}, request->slotID, request->materialID};

                m_materialAssignmentPending = true;
                m_materialAssignmentStatus = "Pending material-slot assignment.";
            }
        }
        else
        {
            m_inspectorPanel.Draw(
                m_workspace.GetInspector(), projectPaths, assetRegistry,
                materialPreview,
                m_materialLeaveAction != MaterialLeaveAction::None);
        }
    }

    if(disableInspector)
    {
        ImGui::EndDisabled();
    }

    if(!objectView || !m_workspace.InspectorShown())
    {
        m_physicsInspection.reset();
        m_triggerInspection.reset();
        m_controllerInspection.reset();
        m_cameraInspection.reset();
        m_lightInspection.reset();
        m_airMotorInspection.reset();
        m_mistEmitterInspection.reset();
        m_scriptInspection.reset();
        m_inspectorPanel.ReleaseSceneObjectPreview();
        m_inspectorPanel.DismissSceneMaterialPicker();
    }

    inspectorPhase.End();
    EditorPhaseTiming::Scope materialRevisionsPhase(PhaseTiming(), EditorPhaseTiming::Phase::MaterialRevisions);
    ProcessMaterialLocateRequest(projectPaths,assetRegistry);

    if(m_inspectorPanel.TakeRefreshRequest() && m_materialLeaveAction == MaterialLeaveAction::None &&
       m_inspectorTarget == InspectorTarget::Asset)
    {
        if(m_inspectorPanel.HasUnsavedChanges())
        {
            m_materialLeaveAction = MaterialLeaveAction::Refresh;
        }
        else
        {
            m_inspectorPanel.LoadSelection(m_inspectedAssetSelection, projectPaths, assetRegistry);
        }
    }

    // Asset editor tabs: every material session (Inspector's and tabs') autosaves and reports its revisions here.
    ProcessMaterialSessions(demoScene, projectPaths, assetRegistry, m_materialLeaveAction != MaterialLeaveAction::None);
    DrawMaterialLeaveConfirmation(demoScene, projectPaths, assetRegistry);

    // Materials re-published by the Inspector's Texture Import.
    for(auto& saved : m_inspectorPanel.TakeSavedMaterialRevisions())
    {
        // Bind the owned receipt to this scene instance, never to an object selection.
        const auto* fileScene = dynamic_cast<const FileBackedDemoScene*>(&demoScene);

        if(fileScene)
        {
            const auto versions = fileScene->GetMaterialVersions(saved.projectIdentity, saved.assetID);

            if(versions && !versions->versions.empty())
            {
                m_savedMaterialRevisions.push_back({std::move(saved), versions->catalogIdentity,
                    fileScene->GetRuntimeIdentity(), scene.GetStructureRevision()});
            }
        }
    }

    materialRevisionsPhase.End();
    EditorPhaseTiming::Scope modalsPhase(PhaseTiming(), EditorPhaseTiming::Phase::ModalsAndViewport);
    m_assetBrowser.DrawRenameModal(IsSceneEditingLocked() || HasUnsavedAssetEdits() ||
        m_materialLeaveAction != MaterialLeaveAction::None || m_sceneOperationPending);
    m_sceneMembership.Draw(IsSceneEditingLocked() || HasUnsavedAssetEdits() ||
        m_materialLeaveAction != MaterialLeaveAction::None || m_sceneOperationPending);

    m_assetBrowser.DrawDeletionConfirmation(IsSceneEditingLocked() || HasUnsavedAssetEdits() ||
        m_materialLeaveAction != MaterialLeaveAction::None || m_sceneOperationPending);
    m_assetBrowser.DrawMissingCleanupDialog(IsSceneEditingLocked() || HasUnsavedAssetEdits() ||
        m_materialLeaveAction != MaterialLeaveAction::None || m_sceneOperationPending);

    DrawBuildGame(demoScene);
    DrawVoxelWindow(demoScene);
    PollThreadSettle(demoScene, projectPaths);
    DrawThreadsWindow(demoScene);
    DrawUVTilingMigrationWindow(demoScene, projectPaths, assetRegistry);
    DrawAccumulationBrushWindow(demoScene, projectPaths, assetRegistry);
    DrawWorldMap(demoScene);
    DrawAirWindow(demoScene, debugUI);
    DrawSkyWindow(demoScene);
    DrawWorldWindow(demoScene);
    if(m_workspace.IsAssetMode())
    {
        // An asset tab is in front: the level keeps rendering behind it, but takes no viewport input.
        SuspendViewportInteraction();
        // Later code still begins "Scene Viewport" (the scene context-menu host). Begin it first here, with no background,
        // so this frame's flags leave an invisible, input-less window instead of an empty dark panel over the tab.
        ImGui::Begin("Scene Viewport", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus);
        EditorWorkspace::KeepCurrentWindowBehindFloatingUI();
        ImGui::End();
        DrawActiveAssetTab(projectPaths, assetRegistry, materialPreview,
            m_materialLeaveAction != MaterialLeaveAction::None || IsSceneEditingLocked());
    }
    else
    {
        DrawSceneViewport(sceneTextureHandle, sceneWidth, sceneHeight);
        DrawMeshDropTarget(demoScene, projectPaths, assetRegistry);
        DrawMaterialDropTarget(demoScene, projectPaths, assetRegistry);
    }
    modalsPhase.End();
    EditorPhaseTiming::Scope sceneInspectorPhase(PhaseTiming(), EditorPhaseTiming::Phase::SceneInspectorWindow);

    const ImGuiIO& io = ImGui::GetIO();

    const bool viewportWasFocused = m_viewportFocused;
    m_viewportFocused = ViewportCameraInput::UpdateFocus(m_viewportFocused, m_cameraLooking, m_viewportHovered);

    if(io.AppFocusLost || m_sceneOperationPending || m_viewportImage.size.x <= 0.0f || m_workspace.IsSplitterDragging())
    {
        m_viewportFocused = false;
    }

    // Hot reload: Ctrl+R rebuilds changed scripts, in Edit mode and during Play (not while a text field has the keyboard).
    if(!io.WantTextInput && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_R))
    {
        m_scriptReloadRequested = true;
    }

    if(m_viewportFocused && !IsGamePlaying() && !io.WantTextInput && !ImGuizmo::IsUsing() &&
        !ImGui::IsMouseDown(ImGuiMouseButton_Right))
    {
        if (ImGui::IsKeyPressed(ImGuiKey_W, false))
        {
            m_gizmoMode = GizmoMode::Translate;
        }
        else if (ImGui::IsKeyPressed(ImGuiKey_E, false))
        {
            m_gizmoMode = GizmoMode::Rotate;
        }
        else if (!io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_R, false))
        {
            m_gizmoMode = GizmoMode::Scale;
        }
    }

    if (m_showEditorPanel)
    {
        if (ImGui::Begin("Scene Inspector", &m_showEditorPanel))
        {
            DrawObjectControls(demoScene);

            ImGui::Separator();

            DrawCamera(demoScene);

            ImGui::Separator();

            DrawEnvironmentOverrideControls(demoScene);

            ImGui::Separator();

            DrawDirectionalLight(demoScene, debugUI);

            ImGui::Separator();

            DrawEnvironmentalHazeControls(demoScene);
            DrawScenePostLookControls(demoScene);

        }

        ImGui::End();
    }

    sceneInspectorPhase.End();
    EditorPhaseTiming::Scope tailPhase(PhaseTiming(), EditorPhaseTiming::Phase::Tail);

    // Projection is driven by the actual render extent, including after Inspector controls.
    demoScene.GetViewSettings().GetCamera().SetAspectRatio(static_cast<float>(sceneWidth) / static_cast<float>(sceneHeight));

    HandleSceneObjectDuplication(demoScene);
    HandleTransformUndo(demoScene);
    HandleTransformRedo(demoScene);

    // Game Play renders from the gameplay camera; the Editor camera stays where Stop returns to it.
    if(!IsGamePlaying())
    {
        UpdateCameraLook(demoScene, m_viewportImage.size.x, m_viewportImage.size.y);
        UpdateCameraMovement(demoScene, deltaTime);
    }
    EditorPhaseTiming::Scope viewportToolsPhase(PhaseTiming(), EditorPhaseTiming::Phase::TailViewportTools);
    // An asset tab in front hides the level viewport: its tools would reopen the empty "Scene Viewport" window over the tab.
    if(!m_workspace.IsAssetMode())
    {
        DrawViewportTools(demoScene, debugUI.GetEditorIcons(), viewportWasFocused);
    }
    viewportToolsPhase.End();
    DrawSceneObjectDeletionControls(demoScene);
    UpdateCharacterDriveInput(demoScene);
}

void Editor::DrawDirectionalLight(IDemoScene& demoScene, const DebugUI& debugUI)
{
    // The Editor viewport camera's own exposure, persisted with the scene; scene Cameras are edited in the inspector.
    if (ImGui::CollapsingHeader("Viewport Camera Exposure", ImGuiTreeNodeFlags_DefaultOpen))
    {
        CameraExposure exposure = demoScene.GetViewSettings().GetViewportExposure();

        if (DrawExposureControls("viewport-exposure", exposure, demoScene.GetViewSettings().GetLightingSettings().referenceEV100,
            &debugUI.GetExposureDisplay()))
        {
            demoScene.GetViewSettings().SetViewportExposure(exposure);
        }
    }

    if (!ImGui::CollapsingHeader("Scene Lighting", ImGuiTreeNodeFlags_DefaultOpen))
    {
        return;
    }

    {
        auto settings = demoScene.GetViewSettings().GetLightingSettings();
        ImGui::TextUnformatted("Directional lights are edited as objects in the hierarchy.");
        // Commit on deactivation only: each change rescales all lighting (reference exposure) or rebuilds the
        // environment (luminance scale), so a drag must not do either every frame.
        // W3: inherited groups show the effective (World or default) value read-only.
        ImGui::BeginDisabled(IsEnvironmentGroupInherited(demoScene, static_cast<int>(FileBackedDemoScene::EnvironmentGroup::Exposure)));
        ImGui::InputFloat("Reference Exposure (EV100)", &settings.referenceEV100, 0.5f, 1.0f, "%.2f");
        bool referenceCommitted = ImGui::IsItemDeactivatedAfterEdit();

        // Lighting is stored at 2^(reference - camera EV) of its displayed value. Far from the camera, dim scenes sink
        // to the 16-bit precision floor and boil under Ray Reconstruction (Foliage_DenseForest: EV 15 vs camera EV 3,
        // 4096x). Warn past 3 EV and offer to match the camera's current effective EV, rounded to whole stops.
        const DebugUI::ExposureDisplay& live = debugUI.GetExposureDisplay();
        if(live.valid && std::isfinite(live.effectiveEV100))
        {
            const double gap = double(settings.referenceEV100) - double(live.effectiveEV100);
            if(std::abs(gap) > 3.0)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f),
                    "Reference is %.1f EV %s the camera (EV %.2f): lighting is stored %.0fx too %s.",
                    std::abs(gap), gap > 0.0 ? "above" : "below", live.effectiveEV100, std::exp2(std::abs(gap)),
                    gap > 0.0 ? "small (noise)" : "large (overflow risk)");
                const float matched = std::clamp(float(std::round(live.effectiveEV100)), Photometry::MinimumReferenceEV100,
                    Photometry::MaximumReferenceEV100);
                const std::string label = "Match camera (EV " + std::to_string(int(matched)) + ")##MatchReferenceEV";
                if(ImGui::SmallButton(label.c_str()))
                {
                    settings.referenceEV100 = matched;
                    referenceCommitted = true;
                }
            }
        }
        ImGui::EndDisabled();
        // Physical sky S4: the environment luminance is the HDRI Sky's intensity, edited in Level > Sky.
        ImGui::TextUnformatted("Environment luminance:");
        ImGui::SameLine();
        if(ImGui::SmallButton("Level > Sky##SceneLightingSky"))
            m_showSkyWindow = true;
        if(referenceCommitted && ValidateSceneLightingSettings(settings))
            demoScene.GetViewSettings().SetLightingSettings(settings);
        ImGui::TextDisabled("Reference exposure fixes the scene's GPU lighting scale (mid-grey metering at this EV).");
    }
}

void Editor::DrawObjectControls(
    IDemoScene& demoScene)
{
    Scene& scene = demoScene.GetScene();

    const auto& objects = scene.GetSlots();

    if (!ImGui::CollapsingHeader("Objects", ImGuiTreeNodeFlags_DefaultOpen))
    {
        return;
    }

    const std::string preview =
        m_selectedObject == InvalidObjectSelection ? "None" : "Object " + std::to_string(m_selectedObject);

    if (ImGui::BeginCombo("Selected Object", preview.c_str()))
    {
        const bool noneSelected = m_selectedObject == InvalidObjectSelection;

        if (ImGui::Selectable("None", noneSelected))
        {
            SelectSceneObject(demoScene, InvalidObjectSelection);
            m_objectInspectionRequested = true;
        }

        for (size_t i = 0; i < objects.size(); ++i)
        {
            const std::string label = "Object " + std::to_string(i);

            const bool selected = m_selectedObject == i;

            if (ImGui::Selectable(label.c_str(), selected))
            {
                SelectSceneObject(demoScene, i);
                m_objectInspectionRequested = true;
            }

            if (selected)
            {
                ImGui::SetItemDefaultFocus();
            }
        }

        ImGui::EndCombo();
    }

    ImGui::Text("Objects: %zu", objects.size());

}

void Editor::DrawSelectedObjectTransformControls(IDemoScene& demoScene)
{
    Scene& scene = demoScene.GetScene();
    const auto& objects = static_cast<const Scene&>(scene).GetSlots();

    if(m_selectedObject >= objects.size())
    {
        return;
    }

    ImGui::BeginDisabled(IsSceneEditingLocked());
    Transform transform = objects.GetLocalTransform(m_selectedObject);

    bool transformChanged = false;

    const Transform originalTransform = transform;

    bool fieldActivated = false;

    bool fieldDeactivated = false;

    InspectorLayout::TextUnformatted("Transform");
    ImGui::PushID(&scene);
    ImGui::PushID(static_cast<int>(m_selectedObject));
    ImGui::PushID("SelectedObjectTransform");

    transformChanged |= InspectorLayout::DragFloat3("Position", &transform.position.x, 0.05f);

    fieldActivated |= ImGui::IsItemActivated();
    fieldDeactivated |= ImGui::IsItemDeactivatedAfterEdit();

    float rotationDegrees[3] = {ToDegrees(transform.rotation.x), ToDegrees(transform.rotation.y),
                                ToDegrees(transform.rotation.z)};

    if(InspectorLayout::DragFloat3("Rotation", rotationDegrees, 0.05))
    {
        transform.rotation =
            Vector3{ToRadians(rotationDegrees[0]), ToRadians(rotationDegrees[1]), ToRadians(rotationDegrees[2])};

        transformChanged = true;
    }

    fieldActivated |= ImGui::IsItemActivated();
    fieldDeactivated |= ImGui::IsItemDeactivatedAfterEdit();

    // W5: a Local Level node is a placement (translation and rotation); it never scales.
    const bool levelRootSelected = SelectionIncludesLevelRoot(demoScene);
    ImGui::BeginDisabled(levelRootSelected);
    const bool scaleEdited = InspectorLayout::DragFloat3("Scale", &transform.scale.x, 0.01f, 0.01f, 100.0f);
    ImGui::EndDisabled();

    if(scaleEdited && !levelRootSelected)
    {
        transform.scale.x = (std::max)(0.01f, transform.scale.x);
        transform.scale.y = (std::max)(0.01f, transform.scale.y);
        transform.scale.z = (std::max)(0.01f, transform.scale.z);

        transformChanged = true;
    }

    fieldActivated |= ImGui::IsItemActivated();
    fieldDeactivated |= ImGui::IsItemDeactivatedAfterEdit();

    if(fieldActivated && !m_transformFieldEditing)
    {
        m_transformFieldEditing = true;
        m_transformFieldUndoObject = m_selectedObject;
        m_transformFieldUndoStart = originalTransform;
        m_transformFieldScene = scene.GetIdentity();

        m_transformFieldRevision = scene.GetStructureRevision();
        m_fieldHistoryTarget = CaptureHistoryTarget(demoScene, m_selectedObject);
        m_fieldHistoryEpoch = m_historyEpoch;
    }

    ImGui::PopID();
    ImGui::PopID();
    ImGui::PopID();

    const auto finite = [](const Vector3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    };

    if(!IsSceneEditingLocked() && m_fieldHistoryTarget && transformChanged && finite(transform.position) && finite(transform.rotation) && finite(transform.scale))
    {
        ApplyObjectTransformEdit(demoScene, m_selectedObject, transform);
    }

    if(fieldDeactivated && m_transformFieldEditing)
    {
        FinishTransformFieldEdit(demoScene);
    }

    if(!m_transformEditStatus.empty())
    {
        ImGui::TextWrapped("%s", m_transformEditStatus.c_str());
    }

    ImGui::EndDisabled();
}

void Editor::FinishTransformFieldEdit(IDemoScene& demoScene)
{
    Scene& scene = demoScene.GetScene();

    if(m_transformFieldEditing && m_fieldHistoryTarget && m_transformFieldScene == scene.GetIdentity() &&
        m_transformFieldRevision == scene.GetStructureRevision())
    {
        const auto index = ResolveHistoryTarget(demoScene, *m_fieldHistoryTarget);

        if(index)
        {
            RecordTransformEdit(std::move(*m_fieldHistoryTarget), m_fieldHistoryEpoch, m_transformFieldUndoStart,
                static_cast<const Scene&>(scene).GetSlots().GetLocalTransform(*index));
        }
    }

    m_transformFieldEditing = false;
    m_transformFieldUndoObject = InvalidObjectSelection;
    m_transformFieldScene = 0;
    m_transformFieldRevision = 0;

    m_fieldHistoryTarget.reset();
}

void Editor::SelectSceneObject(const IDemoScene& demoScene, size_t index, bool toggle)
{
    if(ImGuizmo::IsUsing() || m_gizmoWasUsing) return;
    std::optional<SelectedObjectIdentity> picked;
    if(index < demoScene.GetScene().GetSlots().Count())
    {
        SelectedObjectIdentity identity;
        if(const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene))
        {
            const auto metadata = owner->GetObjectMetadata(index);
            if(!metadata) return;
            // W5 refinement: an entity of a Local in Level Edit selects that Local's placement (its level node).
            identity.objectID = ResolveLevelEditSelection(*owner, metadata->objectID);
        }
        else
        {
            identity.proceduralIndex = index;
        }
        picked = std::move(identity);
    }
    SceneSelection::Select(m_orderedSelection, std::move(picked), toggle);
    // An empty ordered list must not be repopulated from the old active index.
    m_selectedObject = InvalidObjectSelection;
    RefreshSceneSelection(demoScene);
    m_objectInspectionRequested = true;
}

#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
void Editor::SelectObjectsForTesting(const IDemoScene& scene, const std::vector<std::string>& objectIDs)
{
    m_orderedSelection.clear();

    for(const std::string& objectID : objectIDs)
    {
        m_orderedSelection.push_back({objectID});
    }

    m_selectedObject = InvalidObjectSelection;
    RefreshSceneSelection(scene);
}
#endif

void Editor::RefreshSceneSelection(const IDemoScene& demoScene)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene);
    const auto& objects = demoScene.GetScene().GetSlots();
    const auto previous = m_selectedObject;
    // Compatibility with checked engine publication of a new single selection.
    if(m_orderedSelection.empty() && m_selectedObject < objects.size())
    {
        if(owner)
        {
            if(const auto metadata = SelectedObjectMetadata(*owner))
                m_orderedSelection.push_back({metadata->objectID});
        }
        else m_orderedSelection.push_back({{}, m_selectedObject});
    }
    // t1-05: a file-backed scene's resolution holds while the selection and the scene's authored state are unchanged.
    SceneSelectionRefresh& refresh = m_sceneSelectionRefresh;
    const bool cacheable = owner && owner->m_initialized && owner->m_runtime;
    const FileSceneRuntime::AuthoredStamp stamp = cacheable ? owner->m_runtime->GetAuthoredStamp() : FileSceneRuntime::AuthoredStamp{};
    const std::uint64_t validityEpoch = cacheable ? owner->m_runtime->GetValidityEpoch() : 0;

    if(cacheable && refresh.valid && refresh.owner == owner && refresh.stamp == stamp && refresh.validityEpoch == validityEpoch &&
        refresh.ordered == m_orderedSelection)
    {
        m_selectedObjects = refresh.selected;
    }
    else
    {
        m_selectedObjects.clear();
        m_selectedObjects.reserve(m_orderedSelection.size());
        std::erase_if(m_orderedSelection, [&](const SelectedObjectIdentity& identity)
        {
            if(owner)
            {
                const auto metadata = owner->GetObjectMetadata(identity.objectID);
                if(!metadata || metadata->runtimeIndex >= objects.size()) return true;
                m_selectedObjects.push_back(metadata->runtimeIndex);
            }
            else
            {
                if(identity.objectID.size() || identity.proceduralIndex >= objects.size()) return true;
                m_selectedObjects.push_back(identity.proceduralIndex);
            }
            return false;
        });

        refresh.valid = cacheable;
        refresh.owner = owner;
        refresh.stamp = stamp;
        refresh.validityEpoch = validityEpoch;
        refresh.ordered = cacheable ? m_orderedSelection : std::vector<SelectedObjectIdentity>{};
        refresh.selected = cacheable ? m_selectedObjects : std::vector<size_t>{};
    }
    m_selectedObject = m_selectedObjects.empty() ? InvalidObjectSelection : m_selectedObjects.back();
    if(m_selectedObject != previous) m_objectInspectionRequested = true;
}

namespace
{
    // What a gizmo converts an object's transform through: its parent as it is drawn now.
    GroupTransform::ParentFrame GizmoParentFrame(const Scene& scene, size_t index)
    {
        const auto parent = scene.GetHierarchyParent(index);

        if(!parent)
        {
            return {};
        }

        return GroupTransform::ParentFrame(scene.GetSlots().GetPresentationTransform(*parent).currentModel);
    }

    // `sortedSelected` is sorted (Editor::SortedSelection).
    bool HasSelectedAncestor(const Scene& scene, const std::vector<size_t>& sortedSelected, size_t index)
    {
        for(auto parent = scene.GetHierarchyParent(index); parent; parent = scene.GetHierarchyParent(*parent))
        {
            if(std::binary_search(sortedSelected.begin(), sortedSelected.end(), *parent))
            {
                return true;
            }
        }

        return false;
    }
}

void Editor::UpdateGroupGizmo(IDemoScene& demoScene, bool usingGizmo, const Transform& anchorAfter)
{
    if(usingGizmo && !m_gizmoWasUsing)
    {
        try
        {
            auto command = std::make_unique<GroupTransformEdit>();
            command->mode = m_gizmoMode;
            command->edits.reserve(m_selectedObjects.size());
            size_t bytes = sizeof(SceneHistoryEntry) + sizeof(GroupTransformEdit) +
                m_selectedObjects.size() * sizeof(TransformEdit);
            const Scene& scene = demoScene.GetScene();
            const auto& objects = scene.GetSlots();
            m_gizmoGroupFrames.clear();
            m_gizmoGroupAnchor = GizmoParentFrame(scene, m_selectedObject).ToWorld(objects.GetLocalTransform(m_selectedObject));
            const auto& sortedSelection = SortedSelection();

            for(const auto index : m_selectedObjects)
            {
                // Moved by its parent, which is edited too.
                if(HasSelectedAncestor(scene, sortedSelection, index))
                {
                    continue;
                }

                auto target = CaptureHistoryTarget(demoScene, index);
                if(!target) { m_gizmoWasUsing = true; return; }
                if(const auto* persistent = std::get_if<PersistentHistoryTarget>(&*target))
                    bytes += persistent->objectID.capacity() + 1;
                command->edits.push_back({std::move(*target), objects.GetLocalTransform(index), objects.GetLocalTransform(index)});
                m_gizmoGroupFrames.push_back(GizmoParentFrame(scene, index));
            }
            if(bytes > kSceneHistoryPayloadBytes || HasPendingSceneHistoryOperation())
            {
                ReportSceneHistoryFailure("Group transform exceeds history capacity or another operation is pending.");
                m_gizmoWasUsing = true;
                return;
            }
            m_sceneHistory.reserve(kSceneHistoryCapacity);
            m_gizmoHistoryEpoch = m_historyEpoch;
            m_gizmoGroupPayloadBytes = bytes;
            m_gizmoGroupEdit = std::move(command);
        }
        catch(const std::exception& exception)
        {
            ReportSceneHistoryFailure(exception.what());
            m_gizmoWasUsing = true;
            return;
        }
    }

    if(usingGizmo && m_gizmoGroupEdit)
    {
        try
        {
            std::vector<Transform> before, after;
            std::vector<RenderObjectTransformUpdate> updates;
            for(size_t index = 0; index < m_gizmoGroupEdit->edits.size(); ++index)
            {
                before.push_back(m_gizmoGroupFrames[index].ToWorld(m_gizmoGroupEdit->edits[index].before));
            }

            const auto mode = m_gizmoGroupEdit->mode == GizmoMode::Translate ? GroupTransform::Mode::Translate :
                m_gizmoGroupEdit->mode == GizmoMode::Rotate ? GroupTransform::Mode::Rotate : GroupTransform::Mode::Scale;
            std::string error;
            // W5: a Local Level node is a placement and never scales.
            const bool scalesLevel = mode == GroupTransform::Mode::Scale && SelectionIncludesLevelRoot(demoScene);

            if(scalesLevel)
            {
                error = "A level in a World can be moved and rotated, not scaled.";
            }

            if(scalesLevel || !GroupTransform::Calculate(mode, m_gizmoGroupAnchor, anchorAfter, before, after, error))
            {
                if(m_sceneHistoryStatus != "Scene history: " + error) ReportSceneHistoryFailure(error);
            }
            else
            {
                for(size_t index = 0; index < after.size(); ++index)
                {
                    const auto resolved = ResolveHistoryTarget(demoScene, m_gizmoGroupEdit->edits[index].target);
                    if(!resolved) { m_gizmoWasUsing = true; return; }
                    after[index] = m_gizmoGroupFrames[index].ToLocal(after[index], m_gizmoGroupEdit->edits[index].before);
                    updates.push_back({*resolved, after[index]});
                }
                if(!ApplyObjectTransformEdits(demoScene, updates))
                    ReportSceneHistoryFailure("Invalid group transform; no objects were changed.");
                else
                {
                    for(size_t index = 0; index < after.size(); ++index)
                        m_gizmoGroupEdit->edits[index].after = after[index];
                    m_sceneHistoryStatus.clear();
                }
            }
        }
        catch(const std::exception& exception) { ReportSceneHistoryFailure(exception.what()); }
    }
    if(!usingGizmo && m_gizmoWasUsing && m_gizmoGroupEdit)
    {
        const bool changed = std::any_of(m_gizmoGroupEdit->edits.begin(), m_gizmoGroupEdit->edits.end(),
            [](const TransformEdit& edit) { return !SameHistoryTransform(edit.before, edit.after); });
        if(changed && m_historySession && m_historySession->epoch == m_gizmoHistoryEpoch)
        {
            TruncateHistoryRedo();
            AppendSceneHistoryEntry({std::move(m_gizmoGroupEdit), m_gizmoHistoryEpoch, m_gizmoGroupPayloadBytes});
        }
        m_gizmoGroupEdit.reset();
    }
    m_gizmoWasUsing = usingGizmo;
    if(usingGizmo && !m_sceneHistoryStatus.empty()) ImGui::SetTooltip("%s", m_sceneHistoryStatus.c_str());
}

void Editor::DrawTransformGizmo(
    IDemoScene& demoScene,
    float viewportWidth,
    float viewportHeight)
{
    m_viewportGizmoInteractive = false;

    if (m_selectedObject == InvalidObjectSelection || viewportWidth <= 0.0f || viewportHeight <= 0.0f)
    {
        return;
    }

    EditorPhaseTiming::Scope gizmoPhase(PhaseTiming(), EditorPhaseTiming::Phase::TailGizmo);
    Scene& scene = demoScene.GetScene();

    if (IsSceneEditingLocked() || scene.HasPhysicsPresentation())
    {
        // Block the whole selection, including mixed groups and existing drags.
        // Never decompose a simulated model into an authored history entry.
        ImGuizmo::Enable(false);
        m_gizmoGroupEdit.reset();
        m_gizmoWasUsing = false;
        m_gizmoUndoObject = InvalidObjectSelection;
        m_gizmoHistoryTarget.reset();
        m_gizmoRotationDrag.reset();
        return;
    }

    const Scene& constScene = scene;
    const auto& objects = constScene.GetSlots();

    if (m_selectedObject >= objects.size())
    {
        return;
    }

    // The gizmo works in World space. A child's transform is local to its parent (every object of a Local Level is a child of its
    // level's node), so it is converted on the way in and out; the history keeps local transforms.
    const GroupTransform::ParentFrame parentFrame = GizmoParentFrame(constScene, m_selectedObject);
    const Transform localTransform = objects.GetLocalTransform(m_selectedObject);
    Transform transform = parentFrame.ToWorld(localTransform);

    const Camera& camera = demoScene.GetViewSettings().GetCamera();

    Matrix4 view = camera.GetViewMatrix().Transpose();

    Matrix4 projection = camera.GetProjectionMatrix().Transpose();
    // Placement reads presentation; manipulation/history below still edit authored Transform.
    Matrix4 model = parentFrame.IsRoot() ? objects[m_selectedObject].GetPresentationTransform().currentModel.Transpose() :
        transform.GetModelMatrix().Transpose();

    // Append to the image's window: separate root windows have independent display ordering.
    // The first Begin in DrawSceneViewport owns placement, sizing and style for this frame.
    const ImGuiWindowFlags viewportFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGui::Begin("Scene Viewport", nullptr, viewportFlags);

    ImGuizmo::SetOrthographic(false);
    ImGuizmo::SetDrawlist();
    ImGui::GetWindowDrawList()->PushClipRect(m_viewportImage.position,
        ImVec2(m_viewportImage.position.x + viewportWidth, m_viewportImage.position.y + viewportHeight), true);
    ImGuizmo::SetRect(m_viewportImage.position.x, m_viewportImage.position.y, viewportWidth, viewportHeight);
    const bool allowGizmo = !m_marqueeGesture && !ImGui::GetIO().AppFocusLost && !m_sceneOperationPending && !HasPendingSceneHistoryOperation() &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) && !m_cameraLooking && !m_panLeftHeld &&
        !ImGui::GetIO().MouseDown[ImGuiMouseButton_Right] &&
        !ImGui::GetDragDropPayload();
    m_viewportGizmoInteractive = allowGizmo && !m_workspace.IsSplitterDragging() &&
        (m_viewportHovered || ImGuizmo::IsUsing());
    ImGuizmo::Enable(m_viewportGizmoInteractive);

    ImGuizmo::OPERATION operation = ImGuizmo::TRANSLATE;

    switch (m_gizmoMode)
    {
    case GizmoMode::Translate:
        operation = ImGuizmo::TRANSLATE;
        break;
    case GizmoMode::Rotate:
        operation = ImGuizmo::ROTATE;
        break;
    case GizmoMode::Scale:
        operation = ImGuizmo::SCALE;
        break;
    }

    // ImGuizmo rotates incrementally from the matrix it is given. While a rotation drag is in
    // progress give it its own previous continuous output, never the snapped authored rotation,
    // so quantized results cannot feed back into the drag.
    if(m_gizmoRotationDrag && m_gizmoWasUsing && m_gizmoMode == GizmoMode::Rotate)
    {
        model = m_gizmoRotationDrag->continuousModel;
    }

    ImGuizmo::Manipulate(&view.m[0][0], &projection.m[0][0], operation, ImGuizmo::WORLD, &model.m[0][0]);
    ImGui::GetWindowDrawList()->PopClipRect();

    ImGui::End();

    const bool gizmoUsing = ImGuizmo::IsUsing();
    UpdateGizmoRotationDrag(gizmoUsing, model, transform.rotation);

    if(m_selectedObjects.size() > 1 || m_gizmoGroupEdit)
    {
        float position[3], rotation[3], scale[3];
        ImGuizmo::DecomposeMatrixToComponents(&model.m[0][0], position, rotation, scale);
        Transform anchorAfter{{position[0], position[1], position[2]},
            {ToRadians(rotation[0]), ToRadians(rotation[1]), ToRadians(rotation[2])},
            {(std::max)(0.01f, scale[0]), (std::max)(0.01f, scale[1]), (std::max)(0.01f, scale[2])}};

        if(gizmoUsing && m_gizmoMode == GizmoMode::Translate)
        {
            // Only the active (anchor) object lands on the grid; the group keeps its relative
            // offsets. Before the first group frame the anchor's authored value is the start.
            const Vector3 anchorDragStart = m_gizmoGroupEdit ? m_gizmoGroupAnchor.position : transform.position;
            anchorAfter.position = SnapGizmoTranslation(anchorDragStart, anchorAfter.position);
        }
        else if(gizmoUsing && m_gizmoMode == GizmoMode::Rotate)
        {
            // The anchor's twist snaps; GroupTransform then applies the same world rotation to
            // every member around the anchor, preserving the existing pivot and spacing.
            anchorAfter.rotation = ResolveGizmoRotation(anchorAfter.rotation);
        }

        UpdateGroupGizmo(demoScene, gizmoUsing, anchorAfter);
        return;
    }

    if (gizmoUsing && !m_gizmoWasUsing)
    {
        m_gizmoUndoObject = m_selectedObject;
        m_gizmoUndoStart = localTransform;
        m_gizmoHistoryTarget = CaptureHistoryTarget(demoScene, m_selectedObject);
        m_gizmoHistoryEpoch = m_historyEpoch;
    }

    if(gizmoUsing && m_gizmoHistoryTarget)
    {
        float translation[3];
        float rotationDegrees[3];
        float scale[3];

        ImGuizmo::DecomposeMatrixToComponents(&model.m[0][0], translation, rotationDegrees, scale);

        bool changed = false;

        switch (m_gizmoMode)
        {
        case GizmoMode::Translate:
        {
            // ImGuizmo reports a continuous drag position derived from the cursor, not from the
            // snapped value fed back each frame, so snapping from the drag start cannot drift.
            const Vector3 continuousPosition{translation[0], translation[1], translation[2]};
            const Vector3 newPosition = SnapGizmoTranslation(parentFrame.ToWorld(m_gizmoUndoStart).position, continuousPosition);

            if (newPosition.x != transform.position.x || newPosition.y != transform.position.y ||
                newPosition.z != transform.position.z)
            {
                transform.position = newPosition;

                changed = true;
            }

            break;
        }

        case GizmoMode::Rotate:
        {
            const Vector3 newRotation{ToRadians(rotationDegrees[0]), ToRadians(rotationDegrees[1]),
                                      ToRadians(rotationDegrees[2])};

            transform.rotation = ResolveGizmoRotation(newRotation);
            changed = true;
            break;
        }

        case GizmoMode::Scale:
        {
            // W5: a Local Level node is a placement and never scales.
            if(SelectionIncludesLevelRoot(demoScene))
            {
                break;
            }

            transform.scale =
                Vector3{(std::max)(0.01f, scale[0]), (std::max)(0.01f, scale[1]), (std::max)(0.01f, scale[2])};

            changed = true;
            break;
        }
        }

        if (changed)
        {
            ApplyObjectTransformEdit(demoScene, m_selectedObject, parentFrame.ToLocal(transform, m_gizmoUndoStart));
        }
    }

    if(gizmoUsing && !m_transformEditStatus.empty())
    {
        ImGui::SetTooltip("%s", m_transformEditStatus.c_str());
    }

    if(!gizmoUsing && m_gizmoWasUsing && m_gizmoHistoryTarget)
    {
        const auto index = ResolveHistoryTarget(demoScene, *m_gizmoHistoryTarget);

        if(index)
        {
            RecordTransformEdit(std::move(*m_gizmoHistoryTarget), m_gizmoHistoryEpoch, m_gizmoUndoStart,
                static_cast<const Scene&>(scene).GetSlots().GetLocalTransform(*index));
        }

        m_gizmoUndoObject = InvalidObjectSelection;
        m_gizmoHistoryTarget.reset();
    }

    m_gizmoWasUsing = gizmoUsing;
}

void Editor::HandleViewportSelection(
    IDemoScene& demoScene,
    float viewportWidth,
    float viewportHeight,
    bool viewportWasFocused)
{
    // Area lights: a hovered or dragged size handle takes the click.
    if(m_areaLightHandleCaptured && !m_marqueeGesture)
    {
        return;
    }

    if(UpdateViewportMarquee(demoScene))
    {
        return;
    }
    if (!ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    {
        return;
    }

    const ImGuiIO& io = ImGui::GetIO();

    if(!m_viewportHovered || m_sceneOperationPending || m_cameraLooking || m_panLeftHeld ||
        ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle) || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) ||
        ImGuizmo::IsUsing())
    {
        return;
    }

    if (m_viewportGizmoInteractive && m_selectedObject != InvalidObjectSelection && ImGuizmo::IsOver())
    {
        return;
    }

    const ImVec2 mouse(io.MousePos.x - m_viewportImage.position.x, io.MousePos.y - m_viewportImage.position.y);

    if (mouse.x < 0.0f || mouse.y < 0.0f || mouse.x >= viewportWidth || mouse.y >= viewportHeight)
    {
        return;
    }

    // While driving, an unmodified click that acquires keyboard focus must not also
    // replace the controller selection. Once focused, picking and marquee work normally.
    if(m_characterDrive && m_physicsState == PhysicsState::Playing && !viewportWasFocused &&
        m_viewportFocused && !io.KeyShift && !io.KeyCtrl && !io.KeyAlt)
    {
        return;
    }

    const auto icon = PickViewportIcon(demoScene, io.MousePos);
    // A distant level's stand-in is hit like an object, so the click does not go through it to what lies behind.
    const auto slotOwner = [this](size_t slot)
    {
        const size_t owner = m_runtimeSlotOwner ? m_runtimeSlotOwner(slot) : InvalidObjectSelection;
        return owner == InvalidObjectSelection && m_standInLevel && m_standInLevel(slot) ? slot : owner;
    };
    const auto picked = icon ? *icon : PickObject(demoScene, mouse.x, mouse.y, viewportWidth, viewportHeight, slotOwner);
    m_standInNotice.reset();

    if(ReportStandInClick(demoScene, picked, io.MousePos))
    {
        return;
    }

    if(picked != InvalidObjectSelection)
    {
        const bool toggleSelectionMembership = io.KeyShift || io.KeyCtrl;
        SelectSceneObject(demoScene, picked, toggleSelectionMembership);
    }
    else if(m_viewportRendererLifetime != 0 && !ImGui::IsMouseDown(ImGuiMouseButton_Middle))
    {
        StartViewportMarquee(demoScene, mouse);
    }
}

void Editor::ResetTransformGestures()
{
    CancelViewportMarquee();
    m_gizmoGroupEdit.reset();
    m_gizmoWasUsing = false;
    m_gizmoUndoObject = InvalidObjectSelection;
    m_gizmoHistoryTarget.reset();
    m_gizmoRotationDrag.reset();

    m_transformFieldEditing = false;
    m_transformFieldUndoObject = InvalidObjectSelection;
    m_transformFieldScene = 0;
    m_transformFieldRevision = 0;

    m_fieldHistoryTarget.reset();
}

void Editor::HandleTransformUndo(IDemoScene& demoScene)
{
    const auto& io = ImGui::GetIO();

    if(io.KeyCtrl && !io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_Z, false) && !HistoryReplayBlocked())
    {
        // Decal phase P4: while the accumulation brush is on, Ctrl+Z steps back through its strokes first.
        if(m_accumulationBrush.armed && UndoAccumulationStroke(demoScene, false))
        {
            return;
        }

        // A change of the World's levels starts a new history; with nothing left in it, that change is the next one back.
        if(m_historyCursor == 0 && QueueLevelEditUndo(demoScene))
        {
            return;
        }

        ReplaySceneHistory(demoScene, false);
    }
}

void Editor::HandleTransformRedo(IDemoScene& demoScene)
{
    const auto& io = ImGui::GetIO();
    const bool pressed = io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_Y, false) ||
        (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_Z, false)));

    if(pressed && m_accumulationBrush.armed && UndoAccumulationStroke(demoScene, true))
    {
        return;
    }

    if(pressed && !HistoryReplayBlocked())
    {
        ReplaySceneHistory(demoScene, true);
    }
}

void Editor::UpdateCameraLook(
    IDemoScene& demoScene,
    float viewportWidth,
    float viewportHeight)
{
    const ImGuiIO& io = ImGui::GetIO();

    (void)viewportWidth;
    (void)viewportHeight;

    // Use the same ImGui button state even when LMB is reserved from other widgets.
    const bool leftDown = io.MouseDown[ImGuiMouseButton_Left];
    const bool rightDown = io.MouseDown[ImGuiMouseButton_Right];
    m_panLeftHeld = m_panLeftHeld && leftDown;

    const bool interrupted = io.AppFocusLost || (rightDown && !ViewportCameraInput::HasCapture()) ||
       m_sceneOperationPending || m_workspace.IsSplitterDragging() ||
       m_viewportImage.size.x <= 0.0f || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    if(!rightDown || interrupted || (!m_cameraLooking && !m_viewportFocused))
    {
        if (m_cameraLooking)
        {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
        }

        m_cameraLooking = false;
        m_cameraPanning = false;
        if(interrupted)
        {
            m_viewportFocused = false;
            m_viewportRightGesture = false;
            m_viewportRightObject.reset();
        }
        return;
    }

    if (!m_cameraLooking)
    {
        const bool panChord = leftDown && rightDown;
        if(!m_viewportHovered || (!io.MouseClicked[ImGuiMouseButton_Right] && !panChord) || m_sceneOperationPending)
        {
            return;
        }

        if ((!panChord && (ImGuizmo::IsUsing() || m_gizmoWasUsing)) || ImGui::IsAnyItemActive() ||
            ImGui::GetDragDropPayload() || io.WantTextInput)
        {
            return;
        }

        if(panChord && (ImGuizmo::IsUsing() || m_gizmoWasUsing))
        {
            // A chord cancels the in-progress authored gesture, rather than
            // publishing its last mouse delta or recording a partial undo edit.
            if(m_gizmoHistoryEpoch == m_historyEpoch)
            {
                if(m_gizmoGroupEdit)
                {
                    std::vector<RenderObjectTransformUpdate> updates;
                    for(const auto& edit : m_gizmoGroupEdit->edits)
                        if(const auto index = ResolveHistoryTarget(demoScene, edit.target))
                            updates.push_back({*index, edit.before});
                    ApplyObjectTransformEdits(demoScene, updates);
                }
                else if(m_gizmoHistoryTarget)
                {
                    if(const auto index = ResolveHistoryTarget(demoScene, *m_gizmoHistoryTarget))
                        ApplyObjectTransformEdit(demoScene, *index, m_gizmoUndoStart);
                }
            }
            ImGuizmo::Enable(false);
            m_gizmoGroupEdit.reset();
            m_gizmoHistoryTarget.reset();
            m_gizmoUndoObject = InvalidObjectSelection;
            m_gizmoRotationDrag.reset();
            m_gizmoWasUsing = false;
        }

        Camera& camera = demoScene.GetViewSettings().GetCamera();

        const Vector3 direction = camera.GetTarget() - camera.GetPosition();
        const float horizontalLength = std::sqrt(direction.x * direction.x + direction.z * direction.z);

        m_cameraYaw = std::atan2(direction.x, direction.z);

        m_cameraPitch = std::atan2(direction.y, horizontalLength);

        CaptureViewportRightClick(demoScene);
        m_cameraLooking = true;

        ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    }

    ImGui::SetMouseCursor(ImGuiMouseCursor_None);

    if(leftDown != m_cameraPanning)
    {
        m_cameraPanning = leftDown;
        m_panLeftHeld = leftDown;
        // A two-button chord is navigation even without motion: suppress RMB menus.
        // Discard this frame's delta, which may precede the second press/release.
        m_viewportRightDragged = true;
        m_viewportRightObject.reset();
        return;
    }

    if(m_cameraPanning)
    {
        Camera& camera = demoScene.GetViewSettings().GetCamera();
        const Vector3 forward = (camera.GetTarget() - camera.GetPosition()).Normalized();
        // Match LookAt's basis: world up establishes right, then derive local up.
        const Vector3 right = Vector3::Cross(Vector3{0.0f, 1.0f, 0.0f}, forward).Normalized();
        const Vector3 up = Vector3::Cross(forward, right);
        // Mouse deltas are displacement, so do not multiply by frame time.
        constexpr float panSensitivity = 0.002f;
        const Vector3 offset = (right * io.MouseDelta.x - up * io.MouseDelta.y) *
            (ViewportCameraSpeed() * panSensitivity);
        const Vector3 position = camera.GetPosition();
        const Vector3 target = camera.GetTarget();
        camera.SetPosition(position + offset);
        camera.SetTarget(target + offset);
        return;
    }

    ImVec2 delta = io.MouseDelta;

    if(!m_viewportRightDragged)
    {
        if(!ImGui::IsMouseDragging(ImGuiMouseButton_Right))
        {
            return;
        }

        // Apply the accumulated motion once the gesture becomes camera navigation.
        // Motion on the initial press can precede the click and must not rotate the camera.
        delta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Right, 0.0f);
        m_viewportRightDragged = true;
    }

    constexpr float sensitivity = 0.003f;
    m_cameraYaw += delta.x * sensitivity;
    m_cameraPitch -= delta.y * sensitivity;

    m_cameraPitch = (std::clamp)(m_cameraPitch, -1.55334f, 1.55334f);

    const Vector3 direction{std::sin(m_cameraYaw) * std::cos(m_cameraPitch), std::sin(m_cameraPitch),
                            std::cos(m_cameraYaw) * std::cos(m_cameraPitch)};

    Camera& camera = demoScene.GetViewSettings().GetCamera();

    camera.SetTarget(camera.GetPosition() + direction);
}

void Editor::UpdateCameraMovement(
    IDemoScene& demoScene,
    float deltaTime)
{
    if (!m_cameraLooking || m_cameraPanning || deltaTime <= 0.0f)
    {
        return;
    }

    Camera& camera = demoScene.GetViewSettings().GetCamera();

    const Vector3 forward{std::sin(m_cameraYaw) * std::cos(m_cameraPitch), std::sin(m_cameraPitch),
                          std::cos(m_cameraYaw) * std::cos(m_cameraPitch)};

    const Vector3 right{std::cos(m_cameraYaw), 0.0f, -std::sin(m_cameraYaw)};

    const Vector3 up{0.0f, 1.0f, 0.0f};

    Vector3 movement{0.0f, 0.0f, 0.0f};

    if (ImGui::IsKeyDown(ImGuiKey_W))
    {
        movement = movement + forward;
    }

    if (ImGui::IsKeyDown(ImGuiKey_S))
    {
        movement = movement - forward;
    }

    if (ImGui::IsKeyDown(ImGuiKey_D))
    {
        movement = movement + right;
    }

    if (ImGui::IsKeyDown(ImGuiKey_A))
    {
        movement = movement - right;
    }

    if (ImGui::IsKeyDown(ImGuiKey_E) || ImGui::IsKeyDown(ImGuiKey_Space))
    {
        movement = movement + up;
    }

    if (ImGui::IsKeyDown(ImGuiKey_Q))
    {
        movement = movement - up;
    }

    const float length = movement.Length();

    if (length <= 0.000001f)
    {
        return;
    }

    m_viewportRightDragged = true;
    movement = movement * (1.0f / length);

    const float speed = ViewportCameraSpeed();

    const Vector3 offset = movement * (speed * deltaTime);

    camera.SetPosition(camera.GetPosition() + offset);

    camera.SetTarget(camera.GetTarget() + offset);
}

void Editor::DrawCamera(IDemoScene& demoScene)
{
    if (!ImGui::CollapsingHeader("Camera", ImGuiTreeNodeFlags_DefaultOpen))
    {
        return;
    }

    Camera& camera = demoScene.GetViewSettings().GetCamera();

    Vector3 position = camera.GetPosition();

    if (ImGui::DragFloat3("Position", &position.x, 0.05f))
    {
        camera.SetPosition(position);
    }

    Vector3 target = camera.GetTarget();

    if (ImGui::DragFloat3("Target", &target.x, 0.05f))
    {
        camera.SetTarget(target);
    }

    if (ImGui::Button("Default##Camera"))
    {
        demoScene.ResetCamera();
    }
}

void Editor::DrawMaterialLeaveConfirmation(IDemoScene& demoScene, const ProjectPaths& projectPaths,
    const ProjectAssetRegistry& assetRegistry)
{
    if(m_materialLeaveAction != MaterialLeaveAction::None)
    {
        auto decision = InspectorPanel::LeaveDecision::Pending;

        if(m_leaveSession)
        {
            const auto sessionDecision = m_leaveSession->DrawUnsavedConfirmation(projectPaths, assetRegistry);
            decision = sessionDecision == MaterialDetailsPanel::LeaveDecision::Proceed ? InspectorPanel::LeaveDecision::Proceed :
                sessionDecision == MaterialDetailsPanel::LeaveDecision::Cancel ? InspectorPanel::LeaveDecision::Cancel :
                InspectorPanel::LeaveDecision::Pending;
        }
        else
        {
            decision = m_inspectorPanel.DrawUnsavedConfirmation(projectPaths, assetRegistry);
        }

        if(decision == InspectorPanel::LeaveDecision::Proceed)
        {
            switch(m_materialLeaveAction)
            {
            case MaterialLeaveAction::Selection:
                m_inspectedAssetSelection = m_pendingAssetSelection;
                m_inspectorPanel.LoadSelection(m_inspectedAssetSelection, projectPaths, assetRegistry);
                m_inspectorTarget = m_inspectedAssetSelection.empty() ? InspectorTarget::None : InspectorTarget::Asset;
                m_objectInspectionIdentity.reset();
                break;
            case MaterialLeaveAction::ObjectSelection:
                ActivateObjectInspection(demoScene, projectPaths, assetRegistry);
                break;
            case MaterialLeaveAction::Refresh:
                m_inspectorPanel.LoadSelection(m_inspectedAssetSelection, projectPaths, assetRegistry);
                break;
            case MaterialLeaveAction::Hide:
                m_workspace.InspectorVisible() = false;
                break;
            case MaterialLeaveAction::Close:
                m_applicationCloseApproved = true;
                break;
            case MaterialLeaveAction::CloseTab:
                CloseAssetTab(m_leaveTab);
                break;
            case MaterialLeaveAction::SessionRefresh:
                if(m_leaveSession && m_leaveSession->GetRecord())
                {
                    const AssetRecord record = *m_leaveSession->GetRecord();
                    m_leaveSession->Load(record, projectPaths, assetRegistry);
                }

                break;
            default:
                break;
            }

            m_materialLeaveAction = MaterialLeaveAction::None;
            m_leaveSession.reset();
            m_leaveTab = nullptr;
        }
        else if(decision == InspectorPanel::LeaveDecision::Cancel)
        {
            if(m_materialLeaveAction == MaterialLeaveAction::Selection)
            {
                m_assetBrowser.RestoreSelection(m_inspectedAssetSelection);
            }

            if(m_materialLeaveAction == MaterialLeaveAction::Scene)
            {
                m_fileRequest.reset();
            }

            m_materialLeaveAction = MaterialLeaveAction::None;
            m_leaveSession.reset();
            m_leaveTab = nullptr;
        }
    }

}

void Editor::SetSceneOperationPending(bool pending) noexcept
{
    m_sceneOperationPending = pending;
}

Editor::SceneChangeDecision Editor::DrawSceneChangeConfirmation(const std::string& error)
{
    constexpr const char* title = "Unsaved scene changes";

    if (!ImGui::IsPopupOpen(title))
    {
        ImGui::OpenPopup(title);
    }

    SceneChangeDecision decision = SceneChangeDecision::None;

    bool confirmationOpen = true;

    if (ImGui::BeginPopupModal(title, &confirmationOpen, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextUnformatted("Save changes before leaving this scene?");

        if (!error.empty())
        {
            ImGui::TextWrapped("%s", error.c_str());
        }

        if (ImGui::Button("Save"))
        {
            decision = SceneChangeDecision::Save;
        }

        ImGui::SameLine();

        if(ImGui::Button("Don't Save"))
        {
            decision = SceneChangeDecision::Discard;
        }

        ImGui::SameLine();

        if (ImGui::Button("Cancel"))
        {
            decision = SceneChangeDecision::Cancel;
        }

        // Save failure is handled by Engine and reopens the modal next frame.

        if (decision != SceneChangeDecision::None)
        {
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    if(!confirmationOpen)
    {
        decision = SceneChangeDecision::Cancel;
    }

    return decision;
}

void Editor::SuspendViewportInteraction()
{
    CancelViewportMarquee();
    m_viewportRightGesture = false;
    m_viewportRightObject.reset();
    m_sceneContextObject.reset();
    m_openSceneContext = false;

    m_cameraLooking = false;
    m_cameraPanning = false;
    m_panLeftHeld = false;
    m_viewportFocused = false;
    m_viewportHovered = false;
    m_viewportImage = {};
    ImGuizmo::Enable(false);
}

void Editor::OnSceneActivated()
{
    // M8.3: a bake in progress notices the new session and cancels itself; status is the new scene's.
    m_reflectionBakeStatus.Invalidate();
    m_reflectionBakeFailures.clear();
    m_reflectionBakeStatusNext = {};
    // VX.4C.1: a bake belongs to the scene it captured; a new scene cancels it, and nothing it staged survives.
    if(m_voxelBake)
    {
        m_voxelBake.reset();
        m_voxelMessage = "The voxel bake was cancelled: another scene was opened.";
        m_voxelMessageIsError = true;
    }
    m_voxelBakeRequested = false;
    m_voxelStatusCheck.reset();
    m_voxelStatus.reset();
    m_voxelStatusManifest.clear();
    m_voxelStatusRequested = true;
    m_voxelStatusPending = false;
    // VX.4C.2: the overlay showed the previous scene's bake; drop it (the Renderer releases its buffers once the GPU is done).
    ResetVoxelOverlay();
    InvalidateSceneFiles();
    ClearSceneHistory();
    ResetSceneInteractions();
    // R1.1: session values of the AIR configuration belong to the previous scene runtime.
    DiscardAirSimulationOverride();
    m_airSimulationDraft.reset();
    m_airSimulationStatus.clear();
}

void Editor::ResetSceneInteractions()
{
    DismissAddComponentPopup();
    DismissTriggerManagementPopup();
    DismissControllerManagementPopup();
    DismissCameraManagementPopup();
    DismissLightManagementPopup();
    DismissAirMotorManagementPopup();
    DismissMistEmitterManagementPopup();
    DismissScriptManagementPopup();
    DismissAudioManagementPopup();
    m_triggerInspection.reset();
    m_controllerInspection.reset();
    m_cameraInspection.reset();
    m_lightInspection.reset();
    m_airMotorInspection.reset();
    m_airMotorEditStatus.clear();
    m_mistEmitterInspection.reset();
    m_mistEmitterEditStatus.clear();
    m_scriptInspection.reset();
    m_scriptEditStatus.clear();
    m_lightColorGestureActive = false;
    m_triggerEditStatus.clear();
    m_controllerEditStatus.clear();
    m_cameraEditStatus.clear();
    m_lightEditStatus.clear();
    m_transformEditStatus.clear();
    m_pendingMaterialBinding.reset();
    m_viewportMaterialRequest.reset();
    m_materialDropHover.reset();
    m_materialDropStatus.clear();
    m_orderedSelection.clear();
    m_selectedObjects.clear();
    CancelObjectRename();
    m_viewportRightGesture = false;
    m_viewportRightObject.reset();
    m_sceneContextObject.reset();
    m_openSceneContext = false;

    m_sceneObjectDeletionRequest.reset();
    m_sceneObjectDeletionPending.reset();
    m_sceneObjectDeletionStatusObject.reset();
    m_sceneObjectDeletionStatus.clear();

    m_assetBrowser.InvalidateMeshDragIdentity();
    m_meshCreationRequest.reset();
    m_workingMaterialRevisions.clear();
    for(const auto& session : m_materialSessions)
    {
        session->ResetWorkingMaterialNotifications();
    }

    if(const auto& session = m_inspectorPanel.GetMaterialSession())
    {
        session->ResetWorkingMaterialNotifications();
    }
    m_savedMaterialRevisions.clear();
    m_materialAssignmentRequest.reset();
    m_materialAssignmentSelection.reset();
    m_materialAssignmentSlotID.reset();
    m_inspectorPanel.DismissSceneMaterialPicker();
    m_materialAssignmentPending = false;
    m_materialAssignmentStatus.clear();
    m_objectInspectionRequested = false;
    m_objectInspectionIdentity.reset();

    if(m_inspectorTarget == InspectorTarget::SceneObject)
    {
        m_inspectorTarget = InspectorTarget::None;
    }

    if(m_materialLeaveAction == MaterialLeaveAction::ObjectSelection)
    {
        m_materialLeaveAction = MaterialLeaveAction::None;
    }

    m_cameraLooking = false;
    m_cameraPanning = false;
    m_panLeftHeld = false;
    m_viewportFocused = false;

    // Different files may share a display name and structure revision.
    ResetTransformGestures();
    m_selectedObject = InvalidObjectSelection;
    m_selectionSceneName.clear();

    m_selectionScene = 0;
    m_selectionRuntimeIdentity = 0;
    m_selectionStructureRevision = 0;
}

void Editor::ImportFileDrop(
    const std::vector<std::filesystem::path>& files,
    float screenX,
    float screenY,
    const ProjectPaths& paths,
    ProjectAssetRegistry& registry)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    if(m_sceneOperationPending || m_materialLeaveAction != MaterialLeaveAction::None)
    {
        Log::Info("Texture drop rejected while an editor operation is pending.");
        return;
    }

    m_assetBrowser.ImportFileDrop(files, screenX, screenY, paths, registry);
}

void Editor::ProcessAssetDeletion(const ProjectPaths& paths, ProjectAssetRegistry& registry)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    const auto request = m_assetBrowser.TakeDeletionRequest();

    if(!request)
    {
        return;
    }

    std::string error;

    if(HasUnsavedAssetEdits() || m_materialLeaveAction != MaterialLeaveAction::None || m_sceneOperationPending)
    {
        error = "Deletion rejected while editor changes or a scene operation are pending.";
    }
    else if(ProjectAssetRegistry::PathsEqual(request->extension(), ".scene"))
    {
        error = "Scene deletion requires a coordinated lifecycle workflow and is not available in the Asset Browser.";
    }
    else
    {
        ProjectAssetDeletion::RemoveFile(paths, registry, *request, error);
    }

    m_assetBrowser.OnDeletionCompleted(*request, error);

    if(error.empty())
    {
        Log::Info("Deleted project file: " + request->string());
    }
    else
    {
        Log::Error("Project file deletion failed: " + error);
    }

    if(error.empty() && m_inspectedAssetSelection == *request)
    {
        m_inspectedAssetSelection.clear();
        m_pendingAssetSelection.clear();

        if(m_inspectorTarget == InspectorTarget::Asset)
        {
            m_inspectorPanel.LoadSelection({}, paths, registry);
            m_inspectorTarget = InspectorTarget::None;
        }
    }
}

void Editor::ProcessAssetRename(
    const ProjectPaths& paths,
    ProjectAssetRegistry& registry,
    const std::filesystem::path& activeScenePath)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    const auto request = m_assetBrowser.TakeRenameRequest();

    if(!request)
    {
        return;
    }

    std::string error;
    std::filesystem::path destination;

    if(HasUnsavedAssetEdits() || m_materialLeaveAction != MaterialLeaveAction::None || m_sceneOperationPending)
    {
        error = "Rename rejected while editor changes or a scene operation are pending.";
    }
    else if(ProjectAssetRegistry::PathsEqual(request->source.extension(), ".scene"))
    {
        error = "Scene renaming requires a coordinated lifecycle workflow and is not available in the Asset Browser.";
    }
    else if(!activeScenePath.empty() &&
        _wcsicmp(std::filesystem::absolute(request->source).lexically_normal().c_str(),
            std::filesystem::absolute(activeScenePath).lexically_normal().c_str()) == 0)
    {
        error = "The active scene retains its Save path. Open another scene before renaming this file.";
    }
    else
    {
        ProjectAssetRename::RenameFile(paths, registry, request->source, request->stem, destination, error);
    }

    m_assetBrowser.OnRenameCompleted(request->source, destination, error);

    if(!error.empty())
    {
        Log::Error("Project file rename failed: " + error);
    }
    else
    {
        Log::Info("Renamed project file: " + request->source.string() + " -> " + destination.string());

        if(m_inspectedAssetSelection == request->source && request->source != destination)
        {
            m_inspectedAssetSelection = destination;
            m_pendingAssetSelection.clear();

            if(m_inspectorTarget == InspectorTarget::Asset)
            {
                m_inspectorPanel.LoadSelection(destination, paths, registry);
            }
        }
    }
}

// Imports a built-in HDRI into the project's Textures/Environment and returns its asset reference.
bool Editor::ImportBuiltinEnvironment(const ProjectPaths& paths, ProjectAssetRegistry& registry, const std::filesystem::path& source,
    std::string& reference, std::string& error)
{
    const auto destination = paths.GetRoot() / "Textures" / "Environment";
    std::error_code directoryError;
    std::filesystem::create_directories(destination, directoryError);
    std::filesystem::path imported;

    if(!ProjectTextureImportService::Import(paths, registry, source, destination, imported, error))
    {
        return false;
    }

    const auto* record = registry.FindByPath(std::filesystem::relative(imported, paths.GetRoot()));

    if(!record)
    {
        error = "The imported HDRI did not receive a project identity.";
        return false;
    }

    reference = record->id.ToReference();
    return true;
}

void Editor::ProcessSceneMembership(const ProjectPaths& paths, ProjectAssetRegistry& registry, const FileBackedDemoScene* activeScene)
{
    m_sceneMembership.Refresh(paths, registry);
    const auto request = m_sceneMembership.TakeRequest();

    if(!request)
    {
        return;
    }

    using Action = SceneMembershipPanel::Action;
    std::string error;
    std::string message;
    const std::string activeID = activeScene ? std::string(activeScene->GetPersistentSceneID()) : std::string{};
    // The Local Level whose file the operation rewrites.
    const bool rewritesLocal = request->action == Action::Assign || request->action == Action::Unassign ||
        (request->action == Action::CreateWorld && request->local);
    // W4: an open composite World holds its World and every member in memory; changing any of them would leave the preview
    // inconsistent with the files. Other Worlds and Local Levels stay editable.
    const CompositeWorld* composite = activeScene ? activeScene->GetCompositeWorld() : nullptr;
    const auto partOfComposite = [composite](const std::optional<AssetID>& id)
    {
        if(!composite || !id)
        {
            return false;
        }

        const std::string text = id->ToString();
        return text == composite->worldID || std::any_of(composite->levels.begin(), composite->levels.end(),
            [&text](const CompositeWorld::Level& level)
            {
                return level.id == text;
            });
    };
    const bool simulationLocked = m_physicsState != PhysicsState::Stopped || m_gameState != GameState::Editing;

    if(simulationLocked || HasUnsavedAssetEdits() || m_materialLeaveAction != MaterialLeaveAction::None ||
        m_sceneOperationPending)
    {
        error = "Scene membership changes are refused while edits or a scene operation are pending.";
    }
    else if(request->action != Action::Duplicate && (partOfComposite(request->world) || partOfComposite(request->local)))
    {
        // W5: membership of the open World changes only from a fully saved state, and the World is then reopened (rebuilt).
        // Placement and environment are edited in the open World itself, where they are undoable and saved with it.
        const bool rebuildable = request->action == Action::Assign || request->action == Action::CreateAndAssign ||
            request->action == Action::Unassign;
        bool dirty = false;
        std::string dirtyError;

        if(!rebuildable)
        {
            error = "World '" + composite->worldName + "' is open: move or rotate a Local Level with its node in the Scene Hierarchy, "
                "and edit the World's environment in the scene panels.";
        }
        else if(!activeScene->CheckUnsavedChanges(dirty, &dirtyError) || dirty)
        {
            error = dirtyError.empty() ? "Save the open World's documents (Save All) before changing its membership." : dirtyError;
        }
        else
        {
            m_compositeRebuildPath = paths.GetRoot() / composite->worldRelativePath;
        }
    }
    else if(rewritesLocal && request->local && !activeID.empty() && request->local->ToString() == activeID)
    {
        // The open scene's in-memory document and its undo history would no longer match its file, and a later Save or Undo
        // would silently revert the membership. Changing membership of the open scene needs per-level documents (W5).
        error = "This Local Level is the open scene. Open another scene first, then change its World membership.";
    }
    else if(request->action == Action::Duplicate && request->local && !activeID.empty() && request->local->ToString() == activeID)
    {
        bool dirty = false;
        std::string dirtyError;

        if(!activeScene->CheckUnsavedChanges(dirty, &dirtyError) || dirty)
        {
            error = dirtyError.empty() ? "Save the open scene first: a duplicate copies the scene file, not unsaved edits." : dirtyError;
        }
    }

    ProjectSceneMembership::Result result;

    if(error.empty())
    {
        switch(request->action)
        {
        case Action::CreateWorld:
        {
            ProjectSceneMembership::CreateWorldRequest create;
            create.world = {request->worldPath, request->worldName};
            create.environment = request->environment;

            if(request->local)
            {
                create.existingLocal = request->local;
            }
            else
            {
                create.newLocal = ProjectSceneMembership::NewScene{request->localPath, request->localName};
            }

            if(ProjectSceneMembership::CreateWorld(paths, registry, create, result, error))
            {
                message = "Created World '" + request->worldName + "'.";
            }

            break;
        }
        case Action::Assign:
            if(ProjectSceneMembership::AssignLocal(paths, registry, *request->world, *request->local, request->placement, result, error))
            {
                message = "Assigned the Local Level to the World.";
            }

            break;
        case Action::CreateAndAssign:
            if(ProjectSceneMembership::CreateAndAssignLocal(paths, registry, *request->world, {request->localPath, request->localName},
                request->placement, result, error))
            {
                message = "Created and assigned Local Level '" + request->localName + "'.";
            }

            break;
        case Action::Unassign:
            if(ProjectSceneMembership::UnassignLocal(paths, registry, *request->local, result, error))
            {
                message = "Unassigned the Local Level; it is kept as an unassigned Local Level.";
            }

            break;
        case Action::Placement:
            if(ProjectSceneMembership::UpdatePlacement(paths, registry, *request->world, *request->local, request->placement, result, error))
            {
                message = "Placement updated.";
            }

            break;
        case Action::Duplicate:
            if(ProjectSceneMembership::DuplicateLocal(paths, registry, *request->local, {request->localPath, request->localName}, result, error))
            {
                message = "Duplicated as unassigned Local Level '" + request->localName + "'.";
            }

            break;
        case Action::WorldEnvironment:
        {
            // A built-in HDRI becomes a project asset first (as a Local Level's HDRI assignment does), so the World stores a
            // stable reference. The import is its own registry transaction; a refused World edit leaves an unused asset.
            auto environment = request->worldEnvironment;

            if(!request->worldBuiltinEnvironment.empty() &&
                !ImportBuiltinEnvironment(paths, registry, request->worldBuiltinEnvironment, environment.environmentReference, error))
            {
                break;
            }

            if(ProjectSceneMembership::UpdateWorldEnvironment(paths, registry, *request->world, request->expectedEnvironment,
                environment, result, error))
            {
                message = "World environment updated; Local Levels that inherit it follow.";
            }

            break;
        }
        }
    }

    // W3: assignment keeps the Local Level's overrides; say which inherited groups now look different.
    if(error.empty() && !result.environmentChanges.empty())
    {
        message += " The Local Level's effective environment changed: " + result.environmentChanges + ".";
        Log::Warning("Scene membership: " + message);
    }

    m_sceneMembership.OnCompleted(error, message);

    if(!error.empty())
    {
        Log::Error("Scene membership change refused: " + error);
        ReportLifecycleMessage(error);
        m_compositeRebuildPath.clear();
        return;
    }

    Log::Info(message);

    // W5: the open World's membership changed on disk; reopen it. Its history is cleared only when the rebuilt World activates;
    // a failed reopen keeps the current World and its history.
    if(!m_compositeRebuildPath.empty())
    {
        QueueFileRequest(FileRequest{FileRequestType::Load, std::exchange(m_compositeRebuildPath, {})});
    }

    for(const auto& written : result.written)
    {
        Log::Info("  wrote " + written.generic_string());
    }

    m_assetBrowser.InvalidateFileListings();
    // W3: the open Local Level may inherit from a World that changed; the Engine re-reads it and refreshes the preview.
    m_environmentWorldChanged = true;
}

void Editor::ProcessAssetMove(const ProjectPaths& paths, ProjectAssetRegistry& registry)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    const auto request = m_assetBrowser.TakeMoveRequest();
    if(!request)
    {
        return;
    }
    std::string error;
    std::filesystem::path destination;
    if(HasUnsavedAssetEdits() || m_materialLeaveAction != MaterialLeaveAction::None || m_sceneOperationPending)
    {
        error = "Move rejected while editor changes or a scene operation are pending.";
    }
    else if(ProjectAssetRegistry::PathsEqual(request->source.extension(), ".scene"))
    {
        error = "Scene moving requires a coordinated lifecycle workflow and is not available in the Asset Browser.";
    }
    else
    {
        ProjectAssetRename::MoveAssetFile(paths, registry, request->asset.id, request->source,
            request->directory, destination, error);
    }
    m_assetBrowser.OnMoveCompleted(*request, destination, error);
    if(!error.empty())
    {
        Log::Error("Project asset move failed: " + error);
        return;
    }
    if(m_inspectedAssetSelection == request->source)
    {
        m_inspectedAssetSelection = destination;
        m_pendingAssetSelection.clear();
        if(m_inspectorTarget == InspectorTarget::Asset)
        {
            m_inspectorPanel.LoadSelection(destination, paths, registry);
        }
    }
}

void Editor::ProcessMissingAssetCleanup(const ProjectPaths& paths, ProjectAssetRegistry& registry,
    const FileBackedDemoScene* activeScene)
{
    if(IsSceneEditingLocked())
    {
        return;
    }

    const auto request = m_assetBrowser.TakeMissingCleanupRequest();

    if(!request)
    {
        return;
    }

    if(HasUnsavedAssetEdits() || m_materialLeaveAction != MaterialLeaveAction::None || m_sceneOperationPending)
    {
        m_assetBrowser.OnMissingCleanupCompleted("Clean-up refused while editor changes or a scene operation are pending.");
        return;
    }

    // Documents held in memory: the open scene, and an open World with its Local Levels.
    std::vector<std::filesystem::path> open;

    if(activeScene)
    {
        open.push_back(activeScene->GetScenePath());

        if(const CompositeWorld* composite = activeScene->GetCompositeWorld())
        {
            open.push_back(paths.GetRoot() / composite->worldRelativePath);

            for(const auto& level : composite->levels)
            {
                open.push_back(paths.GetRoot() / level.relativePath);
            }
        }
    }

    ProjectMissingAssetCleanup::Report report;
    std::string error;
    const bool cleaned = ProjectMissingAssetCleanup::Run(paths, registry, *request, open, report, error);

    if(!cleaned)
    {
        Log::Error("Clean up missing assets failed: " + error);
        m_assetBrowser.OnMissingCleanupCompleted("Clean-up failed: " + error);
        return;
    }

    const std::string summary = "Cleaned up: " + std::to_string(report.registrationsRemoved) + " Missing asset(s) unregistered, " +
        std::to_string(report.materialReferencesCleared) + " material and " + std::to_string(report.sceneReferencesCleared) +
        " scene reference(s) cleared, " + std::to_string(report.metaDeleted) + " .meta file(s) deleted. Backup: " +
        report.backupDirectory.string();
    Log::Info(summary);

    for(const auto& file : report.filesModified)
    {
        Log::Info("  rewrote " + file);
    }

    for(const auto& line : report.skipped)
    {
        Log::Warning("  kept " + line);
    }

    m_assetBrowser.OnMissingCleanupCompleted(report.skipped.empty() ? std::string{} :
        std::to_string(report.skipped.size()) + " item(s) kept; see the log and " +
        (report.backupDirectory / "cleanup.log").string() + ".");
}

std::optional<Editor::MaterialAssignmentRequest> Editor::TakeMaterialAssignmentRequest()
{
    auto request = std::move(m_materialAssignmentRequest);
    m_materialAssignmentRequest.reset();
    return request;
}

void Editor::OnMaterialAssignmentCompleted(const SceneObjectMetadata& selection, bool succeeded, std::string message)
{
    if(m_materialAssignmentSelection && m_materialAssignmentSelection->runtimeIdentity == selection.runtimeIdentity &&
       m_materialAssignmentSelection->objectID == selection.objectID &&
       m_materialAssignmentSelection->structureRevision == selection.structureRevision)
    {
        m_materialAssignmentPending = false;
        m_materialAssignmentStatus = (succeeded ? "Assigned: " : "Not assigned: ") + std::move(message);

        if(m_materialAssignmentSlotID)
        {
            m_inspectorPanel.OnSlotAssignmentCompleted(selection, *m_materialAssignmentSlotID,
                succeeded, m_materialAssignmentStatus);
        }
    }
}

std::vector<Editor::SceneMaterialSavedRevision> Editor::TakeSavedMaterialRevisions()
{
    return std::exchange(m_savedMaterialRevisions, {});
}

std::vector<Editor::SceneMaterialWorkingRevision> Editor::TakeWorkingMaterialRevisions()
{
    return std::exchange(m_workingMaterialRevisions, {});
}

void Editor::PublishCreatedObjectSelection(
    const Scene& scene, SceneObjectMetadata metadata, std::string activeSceneName) noexcept
{
    // Metadata was resolved through the candidate's persistent-ID mapping before
    // renderer initialization; no allocation or fallible lookup follows publication.
    OnSceneActivated();
    m_selectedObject = metadata.runtimeIndex;
    m_selectionScene = scene.GetIdentity();
    m_selectionRuntimeIdentity = metadata.runtimeIdentity;

    m_selectionSceneName = std::move(activeSceneName);
    m_selectionStructureRevision = scene.GetStructureRevision();

    ObjectInspectionIdentity identity{scene.GetIdentity(), scene.GetStructureRevision()};
    identity.runtimeIdentity = metadata.runtimeIdentity;
    identity.objectID = std::move(metadata.objectID);
    identity.sceneID = std::move(metadata.sceneID);

    m_objectInspectionIdentity = std::move(identity);
    m_inspectorTarget = InspectorTarget::SceneObject;
    m_objectInspectionRequested = true;
}

void Editor::DrawMaterialDropTarget(IDemoScene& scene, const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    m_materialDropHover.reset();
    const auto* dragging = ImGui::GetDragDropPayload();
    if(!dragging || !dragging->IsDataType(MaterialDragPayloadType) ||
        m_viewportImage.size.x <= 0.0f || m_viewportImage.size.y <= 0.0f)
        return;
    if(ImGui::GetIO().AppFocusLost || m_workspace.IsSplitterDragging() || ImGuizmo::IsUsing() ||
        m_gizmoWasUsing || m_cameraLooking || m_sceneOperationPending || m_fileRequest ||
        HasBlockingObjectCreation() || (HasPendingSceneHistoryOperation() && !m_pendingMaterialBinding) || m_meshCreationRequest ||
        m_materialAssignmentRequest ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) ||
        ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
        return;
    const ImRect image(m_viewportImage.position, ImVec2(m_viewportImage.position.x + m_viewportImage.size.x,
        m_viewportImage.position.y + m_viewportImage.size.y));
    const auto mouse = ImGui::GetIO().MousePos;
    if(!image.Contains(mouse)) return;

    ImGui::Begin("Scene Viewport");
    if(ImGui::BeginDragDropTargetViewport(ImGui::GetMainViewport(), &image))
    {
        const auto* payload = ImGui::AcceptDragDropPayload(MaterialDragPayloadType,
            ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect);
        if(payload)
        {
            std::string error;
            auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
            std::optional<AssetRecord> material;
            if(payload->Data && payload->DataSize == sizeof(MaterialDragPayload))
            {
                MaterialDragPayload value;
                std::memcpy(&value, payload->Data, sizeof(value));
                material = m_assetBrowser.ValidateMaterialDrag(value, paths, registry, error);
            }
            else error = "Invalid material drag payload.";
            std::optional<SceneObjectMetadata> target;
            // Threads: over a thread, the material goes to that thread (design 3.2) instead of an object's slots.
            bool threadDrop = false;
            if(material && owner)
            {
                std::string threadError;
                threadDrop = DropMaterialOnThread(scene, mouse, material->id.ToReference(),
                    payload->IsDelivery() && m_materialDropDeliveryFrame != ImGui::GetFrameCount(), threadError);
                if(threadDrop)
                {
                    if(payload->IsDelivery()) m_materialDropDeliveryFrame = ImGui::GetFrameCount();
                    if(!threadError.empty()) ImGui::SetTooltip("%s", threadError.c_str());
                    if(!threadError.empty() && payload->IsDelivery()) m_materialDropStatus = threadError;
                }
            }
            if(threadDrop) {}
            else if(material && owner)
            {
                const auto index = PickObject(scene, mouse.x - image.Min.x, mouse.y - image.Min.y,
                    image.GetWidth(), image.GetHeight());
                if(index != InvalidObjectSelection) target = owner->GetObjectMetadata(index);
                if(!target) error = "No resident, triangle-pickable object under the cursor.";
                else if(const auto* mesh = scene.GetScene().GetSlots().GetMesh(target->runtimeIndex);
                    !mesh || !ValidateMeshMetadata(mesh->GetMetadata(), mesh->IsIndexed() ? mesh->GetIndexCount() : mesh->GetVertexCount(), error))
                {
                    target.reset();
                    error = "Target has no compatible resident material-slot layout.";
                }
            }
            else if(material) error = "Material drops require a file-backed scene.";
            if(target) m_materialDropHover = target;
            if(!error.empty()) ImGui::SetTooltip("%s", error.c_str());
            if(payload->IsDelivery() && m_materialDropDeliveryFrame != ImGui::GetFrameCount())
            {
                m_materialDropDeliveryFrame = ImGui::GetFrameCount();
                if(target && material) QueueViewportMaterialDrop(scene, *target, material->id);
                else m_materialDropStatus = "Material drop rejected: " + error;
                m_materialDropHover.reset();
            }
        }
        ImGui::EndDragDropTarget();
    }
    ImGui::End();
}

void Editor::DrawMeshDropTarget(const IDemoScene& scene, const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    const ImGuiPayload* dragging = ImGui::GetDragDropPayload();

    if(!dragging || !dragging->IsDataType(MeshDragPayloadType) ||
        m_viewportImage.size.x <= 0.0f || m_viewportImage.size.y <= 0.0f)
    {
        return;
    }

    if(ImGui::GetIO().AppFocusLost || m_workspace.IsSplitterDragging() || ImGuizmo::IsUsing() ||
        m_gizmoWasUsing || m_cameraLooking || m_sceneOperationPending || m_fileRequest ||
        HasBlockingObjectCreation() || HasPendingSceneHistoryOperation() || m_meshCreationRequest ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) ||
        ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
    {
        return;
    }

    const ImRect image(m_viewportImage.position, ImVec2(
        m_viewportImage.position.x + m_viewportImage.size.x,
        m_viewportImage.position.y + m_viewportImage.size.y));
    const ImVec2 mouse = ImGui::GetIO().MousePos;

    if(!image.Contains(mouse))
    {
        return;
    }

    // The viewport intentionally has NoInputs. This ImGui target accepts a
    // rectangle without requiring a hovered input window, preserving picking.
    ImGui::Begin("Scene Viewport");

    if(ImGui::BeginDragDropTargetViewport(ImGui::GetMainViewport(), &image))
    {
        const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(MeshDragPayloadType);

        if(payload && payload->IsDelivery() && m_meshDropDeliveryFrame != ImGui::GetFrameCount())
        {
            m_meshDropDeliveryFrame = ImGui::GetFrameCount();
            const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
            MeshDragPayload meshPayload;
            std::string error;
            std::optional<AssetRecord> record;

            if(!owner)
            {
                error = "Mesh drops require an active file-backed scene.";
            }
            else if(payload->DataSize != sizeof(MeshDragPayload) || !payload->Data)
            {
                error = "Mesh drop has an invalid payload size.";
            }
            else
            {
                std::memcpy(&meshPayload, payload->Data, sizeof(meshPayload));
                record = m_assetBrowser.ValidateMeshDrag(meshPayload, paths, registry, error);
            }

            Transform placement;

            if(record && !FindMeshDropPosition(*owner, mouse.x - image.Min.x, mouse.y - image.Min.y,
                image.GetWidth(), image.GetHeight(), placement.position))
            {
                record.reset();
                error = "No finite forward placement is available at this cursor position.";
            }

            if(record)
            {
                m_meshCreationRequest = MeshCreationRequest{record->id.ToReference(),
                    record->relativePath.stem().string(), placement, owner->GetRuntimeIdentity()};
                m_meshCreationStatus = "Creating mesh at cursor...";
            }
            else
            {
                OnMeshCreationCompleted(false, error);
            }
        }

        ImGui::EndDragDropTarget();
    }

    ImGui::End();
}

std::optional<Editor::MeshCreationRequest> Editor::TakeMeshCreationRequest()
{
    return std::exchange(m_meshCreationRequest, std::nullopt);
}

void Editor::OnMeshCreationCompleted(bool succeeded, const std::string& error)
{
    m_meshCreationStatus = succeeded ? "Mesh created at cursor. Save the scene to persist it." :
        "Mesh drop rejected: " + error;

    if(!succeeded)
    {
        Log::Warning(m_meshCreationStatus);
    }
}


bool Editor::SceneObjectDeletionBlocked() const
{
    if (IsSceneEditingLocked())
    {
        return true;
    }

    return HasPendingSceneHistoryOperation() || m_sceneOperationPending || m_sceneObjectDeletionPending || m_sceneObjectDeletionRequest ||
        m_fileRequest || m_meshCreationRequest || m_materialAssignmentRequest ||
        m_materialLeaveAction != MaterialLeaveAction::None || HasBlockingObjectCreation() ||
        m_workspace.IsSplitterDragging() || ImGui::GetDragDropPayload() || ImGui::GetIO().AppFocusLost ||
        m_viewportImage.size.x <= 0.0f || m_viewportImage.size.y <= 0.0f;
}

bool Editor::SceneObjectDeletionMatches(const IDemoScene& scene, const SceneObjectMetadata& selection) const
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    const auto current = owner ? owner->GetObjectMetadata(selection.objectID) : std::nullopt;

    return current &&
        current->sceneID == selection.sceneID && current->runtimeIdentity == selection.runtimeIdentity &&
        current->structureRevision == selection.structureRevision && current->runtimeIndex == selection.runtimeIndex;
}

void Editor::CaptureViewportRightClick(const IDemoScene& scene)
{
    m_viewportRightObject.reset();
    m_viewportRightGesture = true;
    m_viewportRightDragged = false;

    if(SceneObjectDeletionBlocked() || ImGuizmo::IsOver() || ImGui::GetIO().WantTextInput)
    {
        return;
    }

    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(!owner)
    {
        return;
    }

    const auto mouse = ImGui::GetIO().MousePos;
    const auto index = PickObject(scene, mouse.x - m_viewportImage.position.x,
        mouse.y - m_viewportImage.position.y, m_viewportImage.size.x, m_viewportImage.size.y, m_runtimeSlotOwner);

    if(index != InvalidObjectSelection)
    {
        m_viewportRightObject = owner->GetObjectMetadata(index);
    }
}

void Editor::FinishViewportRightClick(const IDemoScene& scene)
{
    if(!m_viewportRightGesture || !ImGui::IsMouseReleased(ImGuiMouseButton_Right))
    {
        return;
    }

    m_viewportRightGesture = false;
    auto selected = std::exchange(m_viewportRightObject, std::nullopt);
    const auto& io = ImGui::GetIO();
    const bool dragged = m_viewportRightDragged ||
        io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Right] >= io.MouseDragThreshold * io.MouseDragThreshold;

    // Ctrl+right-click (no drag): the Create menu, placing the new object on the first surface under the cursor.
    if(io.KeyCtrl)
    {
        if(dragged || !m_viewportHovered || IsSceneEditingLocked() || ImGuizmo::IsUsing() || ImGui::IsAnyItemActive() ||
            io.WantTextInput || ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
        {
            return;
        }

        const ImVec2 mouse(io.MousePos.x - m_viewportImage.position.x, io.MousePos.y - m_viewportImage.position.y);
        Vector3 point;
        Vector3 normal;
        m_sceneCreateHit.reset();

        if(RaycastViewportSurface(scene, mouse, point, normal))
        {
            m_sceneCreateHit = SurfacePlacement{point, normal};
        }

        m_openSceneCreate = true;
        return;
    }

    if(!selected || dragged || !m_viewportHovered || SceneObjectDeletionBlocked() ||
        ImGuizmo::IsUsing() || ImGuizmo::IsOver() || ImGui::IsAnyItemActive() || io.WantTextInput ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
    {
        return;
    }

    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    const auto current = owner ? owner->GetObjectMetadata(selected->objectID) : std::nullopt;

    if(!current || current->runtimeIdentity != selected->runtimeIdentity ||
        current->sceneID != selected->sceneID || current->structureRevision != selected->structureRevision)
    {
        return;
    }

    const auto index = PickObject(scene, io.MousePos.x - m_viewportImage.position.x,
        io.MousePos.y - m_viewportImage.position.y, m_viewportImage.size.x, m_viewportImage.size.y, m_runtimeSlotOwner);

    if(index != current->runtimeIndex)
    {
        return;
    }

    OpenSceneObjectContext(scene, *current);
}

void Editor::OpenSceneObjectContext(const IDemoScene& scene, const SceneObjectMetadata& target)
{
    if(!m_historySession || !SceneObjectDeletionMatches(scene, target) ||
        !RenameSessionMatches(scene, *m_historySession))
    {
        return;
    }

    m_sceneContextObject = target;
    m_sceneContextEpoch = m_historySession->epoch;
    m_openSceneContext = true;

    SelectSceneObject(scene, target.runtimeIndex);
    m_objectInspectionRequested = true;
}

void Editor::QueueSceneObjectDeletion(const IDemoScene& scene, const SceneObjectMetadata& selection)
{
    if(SceneObjectDeletionBlocked() || !SceneObjectDeletionMatches(scene, selection))
    {
        return;
    }

    m_sceneObjectDeletionRequest = selection;
    m_sceneObjectDeletionPending = selection;
    m_sceneObjectDeletionStatusObject = selection;
    m_sceneObjectDeletionStatus = "Deleting scene object...";
}

void Editor::DrawSceneObjectDeletionControls(IDemoScene& scene)
{
    if(m_sceneObjectDeletionStatusObject && !SceneObjectDeletionMatches(scene, *m_sceneObjectDeletionStatusObject))
    {
        m_sceneObjectDeletionStatusObject.reset();
        m_sceneObjectDeletionStatus.clear();
    }

    const auto& io = ImGui::GetIO();

    if(io.AppFocusLost || !m_viewportFocused || SceneObjectDeletionBlocked())
    {
        m_viewportRightGesture = false;
        m_viewportRightObject.reset();
    }

    FinishViewportRightClick(scene);

    // Hierarchy keyboard navigation normally sets WantCaptureKeyboard itself.
    // Its focused window may own Delete, but active edits, gestures and popups may not.
    const ImGuiWindow* keyboardWindow = ImGui::GetCurrentContext()->NavWindow;
    const bool hierarchyHasKeyboardFocus = keyboardWindow &&
        keyboardWindow->RootWindow == ImGui::FindWindowByName("Hierarchy");
    const bool hierarchyKeyboardAllowed = m_workspace.HierarchyShown() && m_hierarchyPanel.IsFocused() &&
        hierarchyHasKeyboardFocus && ImGui::TestKeyOwner(ImGuiKey_Delete, ImGuiKeyOwner_NoOwner) &&
        !m_hierarchyPanel.IsRenaming() && !m_openSceneContext && !HistoryReplayBlocked();
    const bool keyboardAllowed = (ViewportOwnsKeyboard() || hierarchyKeyboardAllowed) &&
        !SceneObjectDeletionBlocked();

    if(keyboardAllowed && ImGui::IsKeyPressed(ImGuiKey_Delete, false) && !(ViewportOwnsKeyboard() && HandleThreadsDelete(scene)))
    {
        const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
        const auto selected = owner ? SelectedObjectMetadata(*owner) : std::nullopt;

        if(selected && m_selectionStructureRevision == selected->structureRevision)
        {
            QueueSceneObjectDeletion(scene, *selected);
        }
    }

    DrawSceneObjectContextMenu(scene);
}

void Editor::DrawSceneObjectContextMenu(IDemoScene& scene)
{
    // Both entry points use this stable popup host and the same captured target.
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGui::Begin("Scene Viewport", nullptr, flags);

    if(m_openSceneContext && m_materialLeaveAction == MaterialLeaveAction::None)
    {
        ImGui::OpenPopup("SceneObjectContext");
        m_openSceneContext = false;
    }

    if(ImGui::BeginPopup("SceneObjectContext"))
    {
        if(!m_sceneContextObject || !m_historySession || m_sceneContextEpoch != m_historySession->epoch ||
            !SceneObjectDeletionMatches(scene, *m_sceneContextObject))
        {
            ImGui::CloseCurrentPopup();
        }
        else
        {
            const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
            const auto current = owner->GetObjectMetadata(m_sceneContextObject->objectID);
            ImGui::TextUnformatted(current->name.c_str());
            ImGui::Separator();

            ImGui::BeginDisabled(SceneObjectDeletionBlocked());

            if(ImGui::MenuItem("Rename"))
            {
                QueueObjectRename(scene, *current);
            }

            if(ImGui::MenuItem("Create Empty Object"))
            {
                QueueHierarchyEmpty(scene, {}, m_reorderStatus);
            }

            if(ImGui::MenuItem("Create Child Empty Object"))
            {
                QueueHierarchyEmpty(scene, current->objectID, m_reorderStatus);
            }

            if(ImGui::MenuItem("Duplicate Object / Subtree"))
            {
                QueueSceneObjectDuplication(scene, *current, m_reorderStatus);
            }

            // ECS phase 8 (8k-3c): the live document (registry extraction).
            const auto liveDocument = owner->m_runtime->GetLiveDocument();
            const auto& document = *liveDocument;
            const auto authored = std::find_if(document.objects.begin(), document.objects.end(),
                [&](const auto& object) { return object.id == current->objectID; });

            if(authored != document.objects.end() && !authored->parentID.empty() && ImGui::BeginMenu("Move to Root"))
            {
                if(ImGui::MenuItem("Keep World"))
                {
                    QueueHierarchyReparent(scene, current->objectID, {}, true, {}, m_reorderStatus);
                }

                if(ImGui::MenuItem("Keep Local"))
                {
                    QueueHierarchyReparent(scene, current->objectID, {}, false, {}, m_reorderStatus);
                }

                ImGui::EndMenu();
            }

            if(const auto* composite = dynamic_cast<const FileBackedDemoScene*>(&scene); composite && !IsSceneEditingLocked())
            {
                DrawMoveToLevelMenu(*composite);
            }

            if(ImGui::MenuItem("Delete Object / Subtree"))
            {
                QueueSceneObjectDeletion(scene, *current);
            }

            ImGui::EndDisabled();
        }

        ImGui::EndPopup();
    }

    if(!m_openSceneContext && !ImGui::IsPopupOpen("SceneObjectContext"))
    {
        m_sceneContextObject.reset();
    }

    if(m_openSceneCreate && m_materialLeaveAction == MaterialLeaveAction::None)
    {
        ImGui::OpenPopup("SceneCreateContext");
    }

    m_openSceneCreate = false;

    if(ImGui::BeginPopup("SceneCreateContext"))
    {
        ImGui::TextDisabled("%s", m_sceneCreateHit ? "Create on surface" : "Create (no surface under the cursor)");
        ImGui::Separator();

        if(const auto choice = DrawSceneCreateMenuItems())
        {
            m_pendingCreatePlacement = m_sceneCreateHit;
            m_hierarchyPanel.QueueCreate(*choice);
        }

        ImGui::EndPopup();
    }

    ImGui::End();
}

std::optional<SceneObjectMetadata> Editor::TakeSceneObjectDeletionRequest()
{
    return std::exchange(m_sceneObjectDeletionRequest, std::nullopt);
}

void Editor::OnSceneObjectDeletionCompleted(const IDemoScene& scene, const SceneObjectMetadata& selection,
    bool succeeded, const std::string& error)
{
    if(!m_sceneObjectDeletionPending ||
        m_sceneObjectDeletionPending->objectID != selection.objectID ||
        m_sceneObjectDeletionPending->runtimeIdentity != selection.runtimeIdentity ||
        m_sceneObjectDeletionPending->structureRevision != selection.structureRevision ||
        m_sceneObjectDeletionPending->sceneID != selection.sceneID)
    {
        return;
    }

    m_sceneObjectDeletionPending.reset();

    if(succeeded || !SceneObjectDeletionMatches(scene, selection))
    {
        m_sceneObjectDeletionStatusObject.reset();
        m_sceneObjectDeletionStatus.clear();
        return;
    }

    m_sceneObjectDeletionStatusObject = selection;
    m_sceneObjectDeletionStatus = "Object deletion failed: " + error;
    Log::Warning(m_sceneObjectDeletionStatus);
}

namespace
{
    bool SameHistoryTransform(const Transform& left, const Transform& right)
    {
        const auto same = [](const Vector3& a, const Vector3& b)
        {
            return a.x == b.x && a.y == b.y && a.z == b.z;
        };
        return same(left.position, right.position) && same(left.rotation, right.rotation) &&
            same(left.scale, right.scale);
    }
}

void Editor::ClearSceneHistory()
{
    m_pendingMaterialBinding.reset();
    m_viewportMaterialRequest.reset();
    m_reorderStatus.clear();
    CancelObjectRename();
    // Session invalidation explicitly cancels requests; late results carry the old epoch.
    m_pendingHistoryReplay.reset();
    m_historyReplayRequest.reset();
    m_duplicationRequest.reset();
    m_stagedDeletionHistory.reset();

    m_sceneHistory.clear();
    m_historyCursor = 0;
    m_historyPayloadBytes = 0;
    m_historySession.reset();
    m_historyCurrentScenePath.clear();

    ++m_historyEpoch;
    m_historyObservedScene = 0;
    m_historyRuntimeIdentity = 0;
    m_historyStructureRevision = 0;

    m_sceneHistoryStatus.clear();
    ResetTransformGestures();
}

void Editor::ReportSceneHistoryFailure(const std::string& error)
{
    m_sceneHistoryStatus = "Scene history: " + error;
    Log::Warning(m_sceneHistoryStatus);
}

bool Editor::UpdateSceneHistorySession(const IDemoScene& demoScene, const ProjectPaths& paths,
    const std::string& name)
{
    std::error_code error;
    const std::filesystem::path project = m_historyProjectRoot.Resolve(paths.GetRoot(), error);
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene);

    if(error || (owner && (owner->GetPersistentSceneID().empty() ||
        m_historySceneProjectRoot.Resolve(owner->GetProjectRoot(), error) != project || error)))
    {
        ClearSceneHistory();
        ReportSceneHistoryFailure("Cannot establish the current project/scene identity; replay is disabled.");
        return false;
    }

    const std::string identity = owner ? std::string(owner->GetPersistentSceneID()) : name;
    const auto path = owner ? owner->GetScenePath().lexically_normal() : std::filesystem::path{};
    const auto runtime = owner ? owner->GetRuntimeIdentity() : 0;
    const auto& scene = demoScene.GetScene();
    const auto revision = scene.GetStructureRevision();
    const bool changed = m_historySession && (m_historySession->projectIdentity != project ||
        m_historySession->sceneIdentity != identity || m_historyCurrentScenePath != path ||
        m_historyObservedScene != scene.GetIdentity() || m_historyRuntimeIdentity != runtime ||
        m_historyStructureRevision != revision);

    if(changed)
    {
        ClearSceneHistory();
    }

    if(!m_historySession)
    {
        if(m_historyEpoch == 0)
        {
            ++m_historyEpoch;
        }

        m_historySession = SceneHistorySession{project, path, identity, m_historyEpoch};
        m_historyCurrentScenePath = path;
        m_historyObservedScene = scene.GetIdentity();
        m_historyRuntimeIdentity = runtime;
        m_historyStructureRevision = revision;
    }

    return true;
}

bool Editor::RebindSceneHistoryAfterSaveAs(const FileBackedDemoScene& scene, const std::filesystem::path& previousPath)
{
    if(!m_historySession)
    {
        return m_sceneHistory.empty();
    }

    std::error_code error;
    const auto project = std::filesystem::canonical(scene.GetProjectRoot(), error);

    if(error || project != m_historySession->projectIdentity ||
        previousPath.lexically_normal() != m_historyCurrentScenePath ||
        m_historySession->sceneIdentity != scene.GetPersistentSceneID() ||
        m_historyRuntimeIdentity != scene.GetRuntimeIdentity() || m_historyObservedScene != scene.GetScene().GetIdentity() ||
        m_historyStructureRevision != scene.GetScene().GetStructureRevision())
    {
        ReportSceneHistoryFailure("Save As did not match the current history session.");
        return false;
    }

    m_historyCurrentScenePath = scene.GetScenePath().lexically_normal();
    return true;
}

bool Editor::RebindSceneHistoryAfterStructureChange(const IDemoScene& demoScene)
{
    // Precondition: a future supported structural command has completed its checked
    // Renderer publication. Never use this to acknowledge arbitrary structural edits.
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene);
    std::error_code error;
    const auto project = owner ? std::filesystem::canonical(owner->GetProjectRoot(), error) :
        std::filesystem::path{};

    if(!owner || !m_historySession || error || project != m_historySession->projectIdentity ||
        owner->GetPersistentSceneID() != m_historySession->sceneIdentity ||
        owner->GetScenePath().lexically_normal() != m_historyCurrentScenePath)
    {
        ReportSceneHistoryFailure("Structural publication does not belong to the current editing session.");
        return false;
    }

    m_historyObservedScene = demoScene.GetScene().GetIdentity();
    m_historyRuntimeIdentity = owner->GetRuntimeIdentity();
    m_historyStructureRevision = demoScene.GetScene().GetStructureRevision();
    return true;
}

std::optional<Editor::HistoryTarget> Editor::CaptureHistoryTarget(const IDemoScene& demoScene, size_t index)
{
    try
    {
        const auto& scene = demoScene.GetScene();

        if(!m_historySession || m_historyObservedScene != scene.GetIdentity() ||
            m_historyStructureRevision != scene.GetStructureRevision() || index >= scene.GetSlots().Count())
        {
            ReportSceneHistoryFailure("Cannot record a transform against stale scene mappings.");
            return std::nullopt;
        }

        // Reserve before the first live change; completion moves the captured target.
        m_sceneHistory.reserve(kSceneHistoryCapacity);

        if(const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene))
        {
            const auto metadata = owner->GetObjectMetadata(index);

            if(!metadata || metadata->runtimeIdentity != m_historyRuntimeIdentity ||
                metadata->sceneID != m_historySession->sceneIdentity ||
                metadata->objectID.capacity() + sizeof(SceneHistoryEntry) + 1 > kSceneHistoryPayloadBytes)
            {
                ReportSceneHistoryFailure("Cannot prepare the edited object's persistent history target.");
                return std::nullopt;
            }

            return PersistentHistoryTarget{metadata->objectID};
        }

        return ProceduralHistoryTarget{index};
    }
    catch(const std::bad_alloc&)
    {
        return std::nullopt;
    }
}

std::optional<size_t> Editor::ResolveHistoryTarget(const IDemoScene& demoScene, const HistoryTarget& target)
{
    const auto& scene = demoScene.GetScene();
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene);

    if(!m_historySession || m_historySession->epoch != m_historyEpoch || m_historyObservedScene != scene.GetIdentity() ||
        m_historyStructureRevision != scene.GetStructureRevision() ||
        (owner && m_historyRuntimeIdentity != owner->GetRuntimeIdentity()))
    {
        ReportSceneHistoryFailure("Scene bindings changed; the history cursor was preserved.");
        return std::nullopt;
    }

    if(const auto* persistent = std::get_if<PersistentHistoryTarget>(&target))
    {
        const auto metadata = owner ? owner->GetObjectMetadata(persistent->objectID) : std::nullopt;

        if(!metadata || metadata->sceneID != m_historySession->sceneIdentity)
        {
            ReportSceneHistoryFailure("Target object '" + persistent->objectID + "' cannot be resolved; cursor preserved.");
            return std::nullopt;
        }

        return metadata->runtimeIndex;
    }

    const auto index = std::get<ProceduralHistoryTarget>(target).objectIndex;

    if(owner || index >= scene.GetSlots().Count())
    {
        ReportSceneHistoryFailure("Procedural target cannot be resolved; the history cursor was preserved.");
        return std::nullopt;
    }

    return index;
}

void Editor::TruncateHistoryRedo()
{
    for(size_t index = m_historyCursor; index < m_sceneHistory.size(); ++index)
    {
        m_historyPayloadBytes -= m_sceneHistory[index].payloadBytes;
    }

    m_sceneHistory.erase(m_sceneHistory.begin() + m_historyCursor, m_sceneHistory.end());
}

void Editor::RecordTransformEdit(HistoryTarget target, std::uint64_t epoch,
    const Transform& before, const Transform& after)
{
    if(SameHistoryTransform(before, after))
    {
        return;
    }

    if(HasPendingSceneHistoryOperation())
    {
        ReportSceneHistoryFailure("A deferred history operation is pending; transform recording was rejected.");
        return;
    }

    if(!m_historySession || epoch != m_historySession->epoch)
    {
        ReportSceneHistoryFailure("Completed transform belongs to a different editing session.");
        return;
    }

    SceneHistoryEntry entry{TransformEdit{std::move(target), before, after}, epoch, sizeof(SceneHistoryEntry)};
    const auto& edit = std::get<TransformEdit>(entry.command);

    if(const auto* persistent = std::get_if<PersistentHistoryTarget>(&edit.target))
    {
        // Capacity accounts conservatively for retained string storage, including SSO.
        entry.payloadBytes += persistent->objectID.capacity() + 1;
    }

    m_sceneHistory.reserve(kSceneHistoryCapacity);
    TruncateHistoryRedo();

    if(entry.payloadBytes > kSceneHistoryPayloadBytes)
    {
        ReportSceneHistoryFailure("Transform command exceeds the 4 MiB history payload limit.");
        return;
    }

    AppendSceneHistoryEntry(std::move(entry));
}

void Editor::AppendSceneHistoryEntry(SceneHistoryEntry entry) noexcept
{
    static_assert(std::is_nothrow_move_constructible_v<SceneHistoryEntry>);
    static_assert(std::is_nothrow_move_assignable_v<SceneHistoryEntry>);

    TruncateHistoryRedo();

    while(m_historyCursor > 0 && (m_sceneHistory.size() >= kSceneHistoryCapacity ||
        m_historyPayloadBytes + entry.payloadBytes > kSceneHistoryPayloadBytes))
    {
        m_historyPayloadBytes -= m_sceneHistory.front().payloadBytes;
        m_sceneHistory.erase(m_sceneHistory.begin());
        --m_historyCursor;
    }

    m_historyPayloadBytes += entry.payloadBytes;
    m_sceneHistory.push_back(std::move(entry));
    m_historyCursor = m_sceneHistory.size();
    m_sceneHistoryStatus.clear();
}

bool Editor::HistoryReplayBlocked() const
{
    if (IsSceneEditingLocked())
    {
        return true;
    }

    const auto& io = ImGui::GetIO();
    return m_marqueeGesture.has_value() || m_renameIntent.has_value() || HasPendingSceneHistoryOperation() || io.WantTextInput || io.AppFocusLost || ImGui::IsAnyItemActive() ||
        ImGuizmo::IsUsing() || m_gizmoWasUsing || m_transformFieldEditing || m_cameraLooking ||
        ImGui::IsMouseDown(ImGuiMouseButton_Right) || m_viewportRightGesture ||
        m_sceneOperationPending || m_sceneObjectDeletionPending || m_sceneObjectDeletionRequest ||
        m_materialAssignmentPending || m_materialAssignmentRequest || m_meshCreationRequest || m_fileRequest ||
        m_materialLeaveAction != MaterialLeaveAction::None || m_workspace.IsSplitterDragging() ||
        ImGui::GetDragDropPayload() ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
}

std::unique_ptr<Editor::ComponentChange> Editor::MakeComponentChange(std::vector<ComponentChange::Item> items) const
{
    return std::make_unique<ComponentChange>(ComponentChange{*m_historySession, std::move(items)});
}

size_t Editor::ComponentChangePayloadBytes(const ComponentChange& change)
{
    const auto pathBytes = [](const std::filesystem::path& path)
    {
        return path.native().capacity() * sizeof(std::filesystem::path::value_type);
    };

    // The values themselves are counted inside each item; only their heap text and lists are added.
    size_t bytes = sizeof(SceneHistoryEntry) + sizeof(ComponentChange) + change.session.sceneIdentity.capacity() +
        pathBytes(change.session.projectIdentity) + pathBytes(change.session.scenePath) +
        change.items.capacity() * sizeof(ComponentChange::Item);

    for(const ComponentChange::Item& item : change.items)
    {
        bytes += item.objectID.capacity() + SceneEcs::ComponentPayloadBytes(item.before) +
            SceneEcs::ComponentPayloadBytes(item.after) - 2 * sizeof(SceneEcs::ComponentValue);
    }

    return bytes;
}

bool Editor::ReplayComponentChange(IDemoScene& scene, const ComponentChange& change, bool redo, std::string& error)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    const FileSceneRuntime::ComponentEditRules& rules = FileSceneRuntime::RulesFor(change.items.front().after);

    if(!owner || !RenameSessionMatches(scene, change.session))
    {
        error = std::string(rules.historyLabel) + " replay belongs to a stale scene session.";
        return false;
    }

    // Resolved by stable id now; the runtime checks every expected value before restoring.
    std::vector<SceneObjectMetadata> selections;
    std::vector<FileSceneRuntime::ComponentEditRequest> requests;
    selections.reserve(change.items.size());
    requests.reserve(change.items.size());

    for(const ComponentChange::Item& item : change.items)
    {
        const SceneObjectMetadata* selection = nullptr;

        if(FileSceneRuntime::UsesSelection(rules))
        {
            auto metadata = owner->GetObjectMetadata(item.objectID, &error);

            if(!metadata)
            {
                return false;
            }

            selections.push_back(std::move(*metadata));
            selection = &selections.back();
        }

        requests.push_back({selection, item.objectID, redo ? item.before : item.after, redo ? item.after : item.before});
    }

    return owner->EditObjectComponents(requests, &error);
}

void Editor::ResetComponentInspection(const SceneEcs::ComponentValue& kind)
{
    switch(kind.index())
    {
    case 1:
        m_triggerInspection.reset();
        ++m_triggerControlsRevision;
        break;
    case 2:
        m_controllerInspection.reset();
        ++m_controllerControlsRevision;
        break;
    case 3:
        m_cameraInspection.reset();
        ++m_cameraControlsRevision;
        break;
    case 4:
        m_lightInspection.reset();
        ++m_lightControlsRevision;
        break;
    case 5:
        m_scriptInspection.reset();
        ++m_scriptControlsRevision;
        break;
    case 6:
    case 7:
        m_audioInspection.reset();
        ++m_audioControlsRevision;
        break;
    case 8:
        m_acousticEditStatus.clear();
        break;
    case 9:
        m_probeEditStatus.clear();
        break;
    case 10:
        m_voxelEditStatus.clear();
        break;
    case 11:
        m_airMotorInspection.reset();
        ++m_airMotorControlsRevision;
        break;
    case 12:
        m_mistEmitterInspection.reset();
        ++m_mistEmitterControlsRevision;
        break;
    case 13:
        // Threads: the Inspector's draft and an edit gesture in progress start again from the replayed value.
        m_threadSetDraft.reset();
        m_threads.editDragging = false;
        m_threads.editBefore.reset();
        m_threads.editDraft.reset();
        break;
    case 14:
    case 15:
        m_streamingDraft.reset();
        break;
    default:
        // Physics keeps no inspection between frames.
        break;
    }
}

void Editor::ReplaySceneHistory(IDemoScene& demoScene, bool redo)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    if((redo && m_historyCursor == m_sceneHistory.size()) || (!redo && m_historyCursor == 0))
    {
        return;
    }

    const auto& entry = m_sceneHistory[redo ? m_historyCursor : m_historyCursor - 1];

    if(!m_historySession || entry.sessionEpoch != m_historySession->epoch)
    {
        ReportSceneHistoryFailure("Command belongs to another load session; cursor preserved.");
        return;
    }

    if(const auto* material = std::get_if<std::unique_ptr<MaterialBindingsEdit>>(&entry.command); material && *material)
    {
        try { QueueMaterialBindingReplay(demoScene, **material, redo); }
        catch(const std::exception& exception) { ReportSceneHistoryFailure(exception.what()); }
        return;
    }

    if(const auto* component = std::get_if<std::unique_ptr<ComponentChange>>(&entry.command); component && *component)
    {
        std::string error;

        if(!ReplayComponentChange(demoScene, **component, redo, error))
        {
            ReportSceneHistoryFailure(error);
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        ResetComponentInspection((*component)->items.front().after);
        m_sceneHistoryStatus.clear();
        return;
    }

    if(const auto* look = std::get_if<std::unique_ptr<PostLookEdit>>(&entry.command); look && *look)
    {
        std::string error;

        if(!ReplayScenePostLook(demoScene, **look, redo, error))
        {
            ReportSceneHistoryFailure(error);
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_scenePostLookStatus.clear();
        m_sceneHistoryStatus.clear();
        return;
    }

    if(const auto* haze = std::get_if<std::unique_ptr<EnvironmentalHazeEdit>>(&entry.command); haze && *haze)
    {
        std::string error;

        if(!ReplayEnvironmentalHaze(demoScene, **haze, redo, error))
        {
            ReportSceneHistoryFailure(error);
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_environmentalHazeStatus.clear();
        m_sceneHistoryStatus.clear();
        return;
    }

    if(const auto* simulation = std::get_if<std::unique_ptr<AirSimulationEdit>>(&entry.command); simulation && *simulation)
    {
        std::string error;

        if(!ReplayAirSimulation(demoScene, **simulation, redo, error))
        {
            ReportSceneHistoryFailure(error);
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_airSimulationDraft.reset();
        m_airSimulationStatus.clear();
        m_sceneHistoryStatus.clear();
        return;
    }

    if(const auto* weather = std::get_if<std::unique_ptr<WeatherEdit>>(&entry.command); weather && *weather)
    {
        std::string error;

        if(!ReplayWeather(demoScene, **weather, redo, error))
        {
            ReportSceneHistoryFailure(error);
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_weatherDraft.reset();
        m_weatherStatus.clear();
        m_sceneHistoryStatus.clear();
        return;
    }

    if(const auto* sky = std::get_if<std::unique_ptr<SkyEdit>>(&entry.command); sky && *sky)
    {
        std::string error;

        if(!ReplaySky(demoScene, **sky, redo, error))
        {
            ReportSceneHistoryFailure(error);
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_physicalSkyDraft.reset();
        m_skyStatus.clear();
        m_sceneHistoryStatus.clear();
        return;
    }

    if(const auto* overrideEdit = std::get_if<std::unique_ptr<EnvironmentOverrideEdit>>(&entry.command); overrideEdit && *overrideEdit)
    {
        std::string error;

        if(!ReplayEnvironmentOverride(demoScene, **overrideEdit, redo, error))
        {
            ReportSceneHistoryFailure(error);
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_environmentOverrideStatus.clear();
        m_sceneHistoryStatus.clear();
        return;
    }

    if(const auto* environment = std::get_if<std::unique_ptr<AirEnvironmentEdit>>(&entry.command); environment && *environment)
    {
        std::string error;

        if(!ReplayAirEnvironment(demoScene, **environment, redo, error))
        {
            ReportSceneHistoryFailure(error);
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_airEnvironmentStatus.clear();
        m_sceneHistoryStatus.clear();
        return;
    }

    if(const auto* mist = std::get_if<std::unique_ptr<MistRenderingEdit>>(&entry.command); mist && *mist)
    {
        std::string error;

        if(!ReplayMistRendering(demoScene, **mist, redo, error))
        {
            ReportSceneHistoryFailure(error);
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_mistRenderingDraft.reset();
        m_mistRenderingStatus.clear();
        m_sceneHistoryStatus.clear();
        return;
    }

    if(const auto* bake = std::get_if<std::unique_ptr<VoxelBakeEdit>>(&entry.command); bake && *bake)
    {
        std::string error;

        if(!ReplayVoxelBake(demoScene, **bake, redo, error))
        {
            ReportSceneHistoryFailure(error);
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_voxelEditStatus.clear();
        m_voxelStatusRequested = true;
        m_sceneHistoryStatus.clear();
        return;
    }

    const auto* ownedDeletion = std::get_if<std::unique_ptr<ObjectDeletion>>(&entry.command);

    if(ownedDeletion && *ownedDeletion)
    {
        const auto* deletion = ownedDeletion->get();
        const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene);

        if(!owner || !CanPreserveSceneHistory(*owner, deletion->session.projectIdentity, deletion->session.epoch))
        {
            ReportSceneHistoryFailure("Deletion replay does not belong to the current editing session.");
            return;
        }

        try
        {
            HistoryReplayIdentity identity{AllocateSceneHistoryOperationID(), m_historyEpoch, redo,
                redo ? deletion->selectionAfter : deletion->selectionBefore};
            // Copy the outbound payload before locking the cursor. No command addresses escape.
            HistoryReplayRequest request{identity, deletion->object, deletion->documentIndex};
            if(deletion->insertion)
            {
                request.bindingSourceID = deletion->selectionBefore;
            }
            request.membership = true;
            request.remove = deletion->insertion ? !redo : redo;

            if(deletion->hierarchy)
            {
                request.delta = *deletion->hierarchy;
                request.deltaRedo = redo;
                request.deltaStamp = CaptureDeltaStamp(demoScene);
                request.bindingSourceID.reset();
                const auto& delta = *deletion->hierarchy;
                const bool removalOnly = delta.changed.empty() &&
                    (redo ? delta.added.empty() && !delta.removed.empty() : delta.removed.empty() && !delta.added.empty());
                const bool insertionOnly = delta.changed.empty() &&
                    (redo ? delta.removed.empty() && !delta.added.empty() : delta.added.empty() && !delta.removed.empty());
                std::string error;

                // ECS phase 6 (6c, 6f): a removal or an insertion is tried in place first (Engine); anything else needs the whole
                // edit now.
                if(!removalOnly && !insertionOnly && !BuildHierarchyReplayEdit(demoScene, request, error))
                {
                    ReportSceneHistoryFailure(error);
                    return;
                }
            }
            m_historyReplayRequest = std::move(request);
            m_pendingHistoryReplay = PendingHistoryReplay{std::move(identity), m_historyCursor};
        }
        catch(const std::exception& exception)
        {
            ReportSceneHistoryFailure(exception.what());
        }

        return;
    }

    const auto* ownedRename = std::get_if<std::unique_ptr<RenameObject>>(&entry.command);

    if(ownedRename && *ownedRename)
    {
        const auto& rename = **ownedRename;
        auto* owner = dynamic_cast<FileBackedDemoScene*>(&demoScene);

        if(!owner || !RenameSessionMatches(demoScene, rename.session))
        {
            ReportSceneHistoryFailure("Rename replay belongs to a stale scene session; cursor preserved.");
            return;
        }

        try
        {
            std::string error;
            const auto current = owner->GetObjectMetadata(rename.objectID, &error);
            const auto& expected = redo ? rename.before : rename.after;
            const auto& replacement = redo ? rename.after : rename.before;

            if(!current || !owner->RenameObject(*current, expected, replacement, &error,
                SceneObjectNamePolicy::ExactHistory))
            {
                ReportSceneHistoryFailure(error);
                return;
            }
        }
        catch(const std::exception& exception)
        {
            ReportSceneHistoryFailure(std::string("Rename replay failed: ") + exception.what());
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_sceneHistoryStatus.clear();
        return;
    }

    const auto* ownedReorder = std::get_if<std::unique_ptr<ReorderObjects>>(&entry.command);

    if(ownedReorder && *ownedReorder)
    {
        const auto& reorder = **ownedReorder;
        auto* owner = dynamic_cast<FileBackedDemoScene*>(&demoScene);

        if(!owner || !RenameSessionMatches(demoScene, reorder.session))
        {
            ReportSceneHistoryFailure("Hierarchy reorder belongs to a stale scene session; cursor preserved.");
            return;
        }

        try
        {
            const SceneObjectOrderIdentity identity{std::string(owner->GetPersistentSceneID()),
                owner->GetRuntimeIdentity(), demoScene.GetScene().GetStructureRevision()};
            std::string error;
            // 8h: the object where the replay expects it, then the move (ECS phase 8: the runtime checks the expected predecessor
            // and moves in place; no whole orders).
            const std::string& expectedPredecessor = redo ? reorder.followedBefore : reorder.followedAfter;
            const std::string& replacementPredecessor = redo ? reorder.followedAfter : reorder.followedBefore;

            if(!owner->MoveObjectInOrder(identity, reorder.objectID, expectedPredecessor, replacementPredecessor, &error))
            {
                ReportSceneHistoryFailure(error.find("changed outside") != std::string::npos ?
                    "Hierarchy reorder replay expected state changed; cursor preserved." : error);
                return;
            }
        }
        catch(const std::exception& exception)
        {
            ReportSceneHistoryFailure(std::string("Hierarchy reorder replay failed: ") + exception.what());
            return;
        }

        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_sceneHistoryStatus.clear();
        return;
    }

    if(const auto* group = std::get_if<std::unique_ptr<GroupTransformEdit>>(&entry.command); group && *group)
    {
        try
        {
            std::vector<RenderObjectTransformUpdate> updates;
            updates.reserve((*group)->edits.size());
            for(const auto& edit : (*group)->edits)
            {
                const auto resolved = ResolveHistoryTarget(demoScene, edit.target);
                if(!resolved)
                {
                    return;
                }

                if(!SameHistoryTransform(demoScene.GetScene().GetSlots().GetLocalTransform(*resolved), redo ? edit.before : edit.after))
                {
                    ReportSceneHistoryFailure("Transform replay expected state changed; cursor preserved.");
                    return;
                }

                updates.push_back({*resolved, redo ? edit.after : edit.before});
            }
            if(!ApplyObjectTransformEdits(demoScene, updates))
            {
                ReportSceneHistoryFailure("Group replay validation failed; no objects changed and cursor preserved.");
                return;
            }
        }
        catch(const std::exception& exception) { ReportSceneHistoryFailure(exception.what()); return; }
        m_historyCursor = redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_sceneHistoryStatus.clear();
        return;
    }

    const auto* transformEdit = std::get_if<TransformEdit>(&entry.command);

    if(!transformEdit)
    {
        ReportSceneHistoryFailure("Unsupported scene history command; cursor preserved.");
        return;
    }

    const auto& edit = *transformEdit;
    const auto index = ResolveHistoryTarget(demoScene, edit.target);

    if(!index)
    {
        return;
    }

    if(!SameHistoryTransform(demoScene.GetScene().GetSlots().GetLocalTransform(*index), redo ? edit.before : edit.after))
    {
        ReportSceneHistoryFailure("Transform replay expected state changed; cursor preserved.");
        return;
    }

    if(!ApplyObjectTransformEdit(demoScene, *index, redo ? edit.after : edit.before))
    {
        ReportSceneHistoryFailure(m_transformEditStatus);
        return;
    }

    if(redo)
    {
        ++m_historyCursor;
    }
    else
    {
        --m_historyCursor;
    }

    m_sceneHistoryStatus.clear();
}

bool Editor::CanPreserveSceneHistory(const IDemoScene& demoScene,
    const std::filesystem::path& canonicalProject, std::uint64_t epoch) const
{
    if(epoch != m_historyEpoch)
    {
        return false;
    }

    if(!m_historySession)
    {
        return m_sceneHistory.empty();
    }

    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene);
    return owner && m_historySession->epoch == epoch &&
        m_historySession->projectIdentity == canonicalProject &&
        m_historySession->sceneIdentity == owner->GetPersistentSceneID() &&
        m_historyCurrentScenePath == owner->GetScenePath().lexically_normal() &&
        m_historyRuntimeIdentity == owner->GetRuntimeIdentity() &&
        m_historyObservedScene == owner->GetScene().GetIdentity() &&
        m_historyStructureRevision == owner->GetScene().GetStructureRevision();
}

void Editor::PublishRestoredObjectSelection(const FileBackedDemoScene& owner,
    std::optional<SceneObjectMetadata> selection, std::string activeSceneName, bool retainGroup) noexcept
{
    const auto& scene = owner.GetScene();
    m_historyObservedScene = scene.GetIdentity();
    m_historyRuntimeIdentity = owner.GetRuntimeIdentity();
    m_historyStructureRevision = scene.GetStructureRevision();

    auto retainedSelection = std::move(m_orderedSelection);
    m_inspectorPanel.DismissTexturePicker();
    m_inspectorPanel.ReleaseSceneObjectPreview();
    SuspendViewportInteraction();
    ResetSceneInteractions();
    if(retainGroup && retainedSelection.size() > 1) m_orderedSelection = std::move(retainedSelection);

    m_selectionSceneName = std::move(activeSceneName);
    m_selectionStructureRevision = scene.GetStructureRevision();
    m_selectionScene = scene.GetIdentity();
    m_selectionRuntimeIdentity = owner.GetRuntimeIdentity();

    if(!selection)
    {
        return;
    }

    m_selectedObject = selection->runtimeIndex;
    ObjectInspectionIdentity identity{scene.GetIdentity(), scene.GetStructureRevision()};
    identity.runtimeIdentity = selection->runtimeIdentity;
    identity.objectID = std::move(selection->objectID);
    identity.sceneID = std::move(selection->sceneID);

    m_objectInspectionIdentity = std::move(identity);
    m_inspectorTarget = InspectorTarget::SceneObject;
    m_objectInspectionRequested = true;
}

bool Editor::HasPendingSceneHistoryOperation() const noexcept
{
    return m_pendingHistoryReplay.has_value() || m_stagedDeletionHistory.has_value() || m_pendingMaterialBinding.has_value();
}

bool Editor::MatchesPendingHistoryReplay(const HistoryReplayIdentity& identity) const noexcept
{
    return m_pendingHistoryReplay && identity.epoch == m_historyEpoch &&
        m_pendingHistoryReplay->identity.operationID == identity.operationID &&
        m_pendingHistoryReplay->identity.epoch == identity.epoch &&
        m_pendingHistoryReplay->identity.redo == identity.redo &&
        m_pendingHistoryReplay->identity.selectionID == identity.selectionID &&
        m_pendingHistoryReplay->cursor == m_historyCursor;
}

std::optional<Editor::HistoryReplayRequest> Editor::TakeSceneHistoryReplayRequest()
{
    return std::exchange(m_historyReplayRequest, std::nullopt);
}

size_t Editor::ObjectDeletionPayloadBytes(const ObjectDeletion& deletion)
{
    // Inline optional values (including Camera) are covered by sizeof(ObjectDeletion).
    const auto bytes = [](const std::string& text) { return text.capacity() + 1; };
    const auto& object = deletion.object;
    size_t size = sizeof(SceneHistoryEntry) + sizeof(ObjectDeletion) + bytes(object.id) + bytes(object.name) +
        bytes(object.meshReference) + bytes(object.materialReference);

    for(const auto& [slot, reference] : object.materialSlotBindings)
    {
        size += sizeof(std::pair<const std::string, std::string>) + 4 * sizeof(void*) + bytes(slot) + bytes(reference);
    }

    size += bytes(deletion.session.sceneIdentity) +
        (deletion.session.projectIdentity.native().capacity() + 1) * sizeof(std::filesystem::path::value_type) +
        (deletion.session.scenePath.native().capacity() + 1) * sizeof(std::filesystem::path::value_type);

    if(deletion.selectionBefore)
    {
        size += bytes(*deletion.selectionBefore);
    }

    if(deletion.selectionAfter)
    {
        size += bytes(*deletion.selectionAfter);
    }

    return size;
}

bool Editor::StageObjectDeletionHistory(SceneObjectDocument object, size_t documentIndex,
    std::optional<std::string> selectionBefore, std::optional<std::string> selectionAfter,
    std::uint64_t operationID, std::uint64_t epoch, bool replay, std::string& error, bool insertion)
{
    if(!m_historySession || epoch != m_historyEpoch || m_historySession->epoch != epoch)
    {
        error = "Deletion history cannot establish the current editing session.";
        return false;
    }

    if(replay)
    {
        if(!m_pendingHistoryReplay || m_pendingHistoryReplay->identity.operationID != operationID ||
            !m_pendingHistoryReplay->identity.redo || m_pendingHistoryReplay->identity.epoch != epoch ||
            m_pendingHistoryReplay->cursor != m_historyCursor || m_historyCursor >= m_sceneHistory.size())
        {
            error = "Redo deletion operation identity is stale.";
            return false;
        }

        const auto* owned = std::get_if<std::unique_ptr<ObjectDeletion>>(&m_sceneHistory[m_historyCursor].command);
        const auto* deletion = owned ? owned->get() : nullptr;

        if(!deletion || deletion->documentIndex != documentIndex || deletion->object.id != object.id ||
            deletion->object.name != object.name || deletion->object.parentID != object.parentID || !SameHistoryTransform(deletion->object.transform, object.transform) ||
            deletion->object.meshReference != object.meshReference ||
            deletion->object.materialReference != object.materialReference ||
            deletion->object.materialSlotBindings != object.materialSlotBindings ||
            deletion->object.physics != object.physics ||
            deletion->object.triggerCollider != object.triggerCollider ||
            deletion->object.characterController != object.characterController ||
            deletion->object.camera != object.camera ||
            deletion->object.light != object.light)
        {
            error = "Redo deletion target changed outside its history command; cursor preserved.";
            return false;
        }

        return true;
    }

    if(HasPendingSceneHistoryOperation())
    {
        error = "Another scene history operation is pending.";
        return false;
    }

    ObjectDeletion deletion{std::move(object), documentIndex, std::move(selectionBefore),
        std::move(selectionAfter), *m_historySession};
    deletion.insertion=insertion;
    const auto bytes = ObjectDeletionPayloadBytes(deletion);

    if(bytes > kSceneHistoryPayloadBytes)
    {
        error = "Deletion rejected: its undo snapshot exceeds the 4 MiB history payload limit.";
        ReportSceneHistoryFailure(error);
        return false;
    }

    m_sceneHistory.reserve(kSceneHistoryCapacity);
    m_stagedDeletionHistory = StagedDeletionHistory{
        SceneHistoryEntry{std::make_unique<ObjectDeletion>(std::move(deletion)), epoch, bytes}, operationID};
    return true;
}

void Editor::CompleteObjectDeletionHistory(std::uint64_t operationID, std::uint64_t epoch,
    bool succeeded, const std::string& error)
{
    if(m_pendingHistoryReplay && m_pendingHistoryReplay->identity.operationID == operationID &&
        m_pendingHistoryReplay->identity.epoch == epoch)
    {
        // The identity borrow remains valid until CompleteSceneHistoryReplay resets
        // pending state; it is not accessed afterward. No success-path allocation.
        CompleteSceneHistoryReplay(m_pendingHistoryReplay->identity, succeeded, error);
        return;
    }

    if(!m_stagedDeletionHistory || m_stagedDeletionHistory->operationID != operationID ||
        m_stagedDeletionHistory->entry.sessionEpoch != epoch || epoch != m_historyEpoch)
    {
        return;
    }

    if(succeeded)
    {
        auto entry = std::move(m_stagedDeletionHistory->entry);
        m_stagedDeletionHistory.reset();
        AppendSceneHistoryEntry(std::move(entry));
        return;
    }

    m_stagedDeletionHistory.reset();
    ReportSceneHistoryFailure(error);
}

std::array<std::uint64_t, 3> Editor::CaptureDeltaStamp(const IDemoScene& scene)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(!owner || !owner->m_runtime)
    {
        return {};
    }

    return {owner->GetScene().GetStructureRevision(), owner->m_runtime->GetFileScene().GetEditRevision(),
        owner->GetScene().GetContentRevision()};
}

bool Editor::BuildHierarchyReplayEdit(const IDemoScene& scene, HistoryReplayRequest& request, std::string& error) const
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(!owner || !request.delta)
    {
        error = "Hierarchy replay has no scene or recorded edit.";
        return false;
    }

    if(request.deltaStamp != CaptureDeltaStamp(scene))
    {
        error = "The scene changed after this undo/redo was prepared; history preserved.";
        return false;
    }

    // The edit's other side, rebuilt from the scene as it is now; refused when a recorded object changed.
    SceneHierarchyEdit edit;

    if(!owner->m_runtime->CaptureLiveDocument(edit.before, &error) ||
        !ApplySceneStructureDelta(edit.before, *request.delta, request.deltaRedo, edit.after, error))
    {
        return false;
    }

    if(request.deltaRedo)
    {
        edit.bindingSources = request.delta->bindingSources;
    }

    request.hierarchy = std::move(edit);
    return true;
}

void Editor::CompleteSceneHistoryReplay(const HistoryReplayIdentity& identity,
    bool succeeded, const std::string& error)
{
    if(!MatchesPendingHistoryReplay(identity))
    {
        return;
    }

    if(succeeded)
    {
        m_historyCursor = identity.redo ? m_historyCursor + 1 : m_historyCursor - 1;
        m_sceneHistoryStatus.clear();
    }
    else
    {
        ReportSceneHistoryFailure("Deferred undo/redo failed: " + error);
    }

    m_pendingHistoryReplay.reset();
    m_historyReplayRequest.reset();
}

void Editor::InvalidateSceneHistoryRedoAfterEdit() noexcept
{
    if(!HasPendingSceneHistoryOperation())
    {
        TruncateHistoryRedo();
    }
}

bool Editor::CommitObjectPhysics(IDemoScene& scene, const SceneObjectMetadata& selection,
    const std::optional<Physics::PhysicsComponent>& before,
    const std::optional<Physics::PhysicsComponent>& after)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    if(IsSceneEditingLocked() || !owner || !m_historySession ||
        !RenameSessionMatches(scene, *m_historySession) || HasPendingSceneHistoryOperation() ||
        m_sceneOperationPending || HasBlockingObjectCreation())
    {
        m_physicsEditStatus = "Physics authoring requires a stopped scene without pending edits.";
        return false;
    }
    if(after && !Physics::ValidatePhysicsComponent(*after, &m_physicsEditStatus)) return false;
    if(before == after) return true;
    try
    {
        auto command = MakeComponentChange({{selection.objectID, before, after}});
        const size_t bytes = ComponentChangePayloadBytes(*command);
        if(bytes > kSceneHistoryPayloadBytes) return false;
        SceneHistoryEntry entry{std::move(command), m_historyEpoch, bytes};
        // Allocate history storage before mutating authored data; append is then noexcept.
        m_sceneHistory.reserve(kSceneHistoryCapacity);
        if(!owner->SetObjectPhysics(selection, before, after, &m_physicsEditStatus)) return false;
        AppendSceneHistoryEntry(std::move(entry));
        m_physicsEditStatus.clear();
        return true;
    }
    catch(const std::exception& exception)
    {
        m_physicsEditStatus = exception.what();
        return false;
    }
}

void Editor::DrawObjectPhysicsControls(IDemoScene& scene)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!owner)
    {
        return;
    }

    std::optional<SceneObjectMetadata> selection(std::in_place);
    SceneObjectDocument object;

    if(!InspectSelection(*owner, *selection, object))
    {
        return;
    }

    // Meshless legacy objects keep access to their existing PhysicsComponent.
    if(object.meshReference.empty() && !object.physics)
    {
        return;
    }

    using Physics::BoxDimensions;
    using Physics::PhysicsComponent;

    // Numeric fields in draft-buffer order. Every shape's stored values persist while
    // inactive, so switching collider type never discards or derives dimensions.
    enum class PhysicsFieldShape
    {
        Box,
        Sphere,
        Capsule,
        Shared
    };

    struct PhysicsNumericField
    {
        const char* label;
        PhysicsFieldShape shape;
        InspectorDragSpec drag;
        float PhysicsComponent::* componentMember = nullptr;
        float BoxDimensions::* boxMember = nullptr;
        float Vector3::* offsetMember = nullptr;

        // Capsule local rotation is stored in radians (Transform convention) but edited
        // in degrees, like the object Rotation control.
        float Vector3::* rotationMember = nullptr;
    };

    // Drag sensitivities per pixel and drag-only limits. Limits stop a drag at the edge of
    // the valid range; typed values are not clamped, so ValidatePhysicsComponent still
    // rejects them with its existing message (for example a typed radius of 0).
    constexpr float largestFloat = (std::numeric_limits<float>::max)();
    static constexpr InspectorDragSpec lengthDrag{0.01f, 0.0f, largestFloat};
    static constexpr InspectorDragSpec offsetDrag{0.01f};
    static constexpr InspectorDragSpec angleDrag{0.25f};
    static constexpr InspectorDragSpec densityDrag{5.0f, 0.0f, largestFloat};
    static constexpr InspectorDragSpec frictionDrag{0.005f, 0.0f, largestFloat};
    static constexpr InspectorDragSpec restitutionDrag{0.005f, 0.0f, 1.0f};

    static constexpr std::array<PhysicsNumericField, 15> numericFields{{
        {"Width (X, m)", PhysicsFieldShape::Box, lengthDrag, nullptr, &BoxDimensions::width},
        {"Height (Y, m)", PhysicsFieldShape::Box, lengthDrag, nullptr, &BoxDimensions::height},
        {"Depth (Z, m)", PhysicsFieldShape::Box, lengthDrag, nullptr, &BoxDimensions::depth},
        {"Radius (m)##Sphere", PhysicsFieldShape::Sphere, lengthDrag, &PhysicsComponent::sphereRadius},
        {"Radius (m)##Capsule", PhysicsFieldShape::Capsule, lengthDrag, &PhysicsComponent::capsuleRadius},
        {"Cylinder Height (Y, m)", PhysicsFieldShape::Capsule, lengthDrag, &PhysicsComponent::capsuleCylinderHeight},
        {"Local Offset X (m)", PhysicsFieldShape::Shared, offsetDrag, nullptr, nullptr, &Vector3::x},
        {"Local Offset Y (m)", PhysicsFieldShape::Shared, offsetDrag, nullptr, nullptr, &Vector3::y},
        {"Local Offset Z (m)", PhysicsFieldShape::Shared, offsetDrag, nullptr, nullptr, &Vector3::z},
        {"Local Rotation X (deg)", PhysicsFieldShape::Capsule, angleDrag, nullptr, nullptr, nullptr, &Vector3::x},
        {"Local Rotation Y (deg)", PhysicsFieldShape::Capsule, angleDrag, nullptr, nullptr, nullptr, &Vector3::y},
        {"Local Rotation Z (deg)", PhysicsFieldShape::Capsule, angleDrag, nullptr, nullptr, nullptr, &Vector3::z},
        {"Density (kg/m3)", PhysicsFieldShape::Shared, densityDrag, &PhysicsComponent::density},
        {"Friction (>= 0)", PhysicsFieldShape::Shared, frictionDrag, &PhysicsComponent::friction},
        {"Restitution (Bounciness, 0..1)", PhysicsFieldShape::Shared, restitutionDrag, &PhysicsComponent::restitution}
    }};
    static_assert(numericFields.size() == std::tuple_size_v<decltype(m_physicsDragDrafts)>);

    const auto fieldValue = [](PhysicsComponent& component, const PhysicsNumericField& field) -> float&
    {
        if(field.boxMember)
        {
            return component.boxDimensions.*field.boxMember;
        }

        if(field.offsetMember)
        {
            return component.colliderLocalPositionOffset.*field.offsetMember;
        }

        if(field.rotationMember)
        {
            return component.capsuleLocalRotation.*field.rotationMember;
        }

        return component.*field.componentMember;
    };

    // Drafts show degrees for rotation fields and the stored value otherwise.
    const auto displayedValue = [&](PhysicsComponent component, const PhysicsNumericField& field)
    {
        const float storedValue = fieldValue(component, field);

        if(field.rotationMember)
        {
            return ToDegrees(storedValue);
        }

        return storedValue;
    };

    const auto storeDisplayedValue = [&](PhysicsComponent& component, const PhysicsNumericField& field, float value)
    {
        if(field.rotationMember)
        {
            fieldValue(component, field) = ToRadians(value);
            return;
        }

        fieldValue(component, field) = value;
    };

    const auto isFieldVisible = [](PhysicsFieldShape shape, Physics::ColliderType colliderType)
    {
        switch(shape)
        {
        case PhysicsFieldShape::Box:
            return colliderType == Physics::ColliderType::Box;

        case PhysicsFieldShape::Sphere:
            return colliderType == Physics::ColliderType::Sphere;

        case PhysicsFieldShape::Capsule:
            return colliderType == Physics::ColliderType::Capsule;

        default:
            return true;
        }
    };

    // Refresh drafts when the inspected object, history epoch or authored value changes.
    const bool changedTarget = !m_physicsInspection || m_physicsInspectionEpoch != m_historyEpoch ||
        m_physicsInspection->objectID != selection->objectID ||
        m_physicsInspection->runtimeIdentity != selection->runtimeIdentity ||
        m_physicsInspection->structureRevision != selection->structureRevision;
    const bool changedValue = m_physicsInspectedValue != object.physics;

    if(changedTarget || changedValue || IsSceneEditingLocked())
    {
        m_physicsInspection = selection;
        m_physicsInspectionEpoch = m_historyEpoch;
        m_physicsInspectedValue = object.physics;

        if(changedTarget)
        {
            m_physicsEditStatus.clear();
        }

        if(object.physics)
        {
            for(size_t index = 0; index < numericFields.size(); ++index)
            {
                m_physicsDragDrafts[index] = displayedValue(*object.physics, numericFields[index]);
            }
        }
    }

    // Widget IDs include the load epoch and stable object identity: drafts cannot migrate on selection.
    ImGui::PushID(static_cast<int>(m_historyEpoch));
    ImGui::PushID(selection->objectID.c_str());
    ImGui::Separator();
    ImGui::BeginDisabled(IsSceneEditingLocked() || HasPendingSceneHistoryOperation());

    bool enabled = object.physics.has_value();

    const bool controllerConflict = object.characterController.has_value() && !object.physics;
    ImGui::BeginDisabled(controllerConflict);

    if(InspectorLayout::Checkbox("Physics", &enabled))
    {
        CommitObjectPhysics(scene, *selection, object.physics,
            enabled ? std::optional<PhysicsComponent>{PhysicsComponent{}} : std::nullopt);
    }

    ImGui::EndDisabled();

    if(controllerConflict)
    {
        ImGui::TextWrapped("Physics is unavailable while Character Controller is attached.");
    }

    if(object.physics)
    {
        auto candidate = *object.physics;
        int bodyType = static_cast<int>(candidate.bodyType);

        if(InspectorLayout::Combo("Body Type", &bodyType, "Static\0Dynamic\0Kinematic\0"))
        {
            // A moving body cannot collide as triangles; its hull can.
            if(static_cast<Physics::BodyType>(bodyType) != Physics::BodyType::Static &&
                candidate.colliderType == Physics::ColliderType::Mesh)
            {
                candidate = WithColliderType(*owner, object, Physics::ColliderType::ConvexHull);
            }

            candidate.bodyType = static_cast<Physics::BodyType>(bodyType);
            CommitObjectPhysics(scene, *selection, object.physics, candidate);
        }

        // Combo indices equal the ColliderType values.
        int colliderType = static_cast<int>(object.physics->colliderType);

        if(InspectorLayout::Combo("Collider Type", &colliderType, object.meshReference.empty() ? "Box\0Sphere\0Capsule\0" :
            "Box\0Sphere\0Capsule\0Convex Hull\0Mesh\0"))
        {
            CommitObjectPhysics(scene, *selection, object.physics,
                WithColliderType(*owner, object, static_cast<Physics::ColliderType>(colliderType)));
        }

        if(Physics::UsesCollisionGeometry(object.physics->colliderType))
        {
            DrawCollisionDataControls(*owner, *selection, object);
        }
        else
        {
            ImGui::TextWrapped("Full dimensions and local offset in meters; independent of visual scale.");
        }

        if(object.physics->colliderType == Physics::ColliderType::Capsule)
        {
            ImGui::TextWrapped("Capsule axis is local +Y. Cylinder height excludes the rounded ends.");
        }

        for(size_t index = 0; index < numericFields.size(); ++index)
        {
            const PhysicsNumericField& field = numericFields[index];

            if(!isFieldVisible(field.shape, object.physics->colliderType))
            {
                continue;
            }

            if(field.componentMember == &PhysicsComponent::density &&
                object.physics->bodyType != Physics::BodyType::Dynamic)
            {
                continue;
            }

            // Dragging and typing change only the draft. A completed drag or typed entry is
            // committed once, so it creates one history entry; Escape restores the draft.
            float& draft = m_physicsDragDrafts[index];
            const InspectorDragResult result = InspectorDragFloatTransformWidth(field.label, draft, field.drag);

            if(result == InspectorDragResult::Committed)
            {
                if(!std::isfinite(draft))
                {
                    m_physicsEditStatus = "Enter a complete finite number; authored value was preserved.";
                }
                else
                {
                    auto edited = *object.physics;
                    storeDisplayedValue(edited, field, draft);
                    CommitObjectPhysics(scene, *selection, object.physics, edited);
                }
            }

            // Rejected and cancelled drafts are discarded, never written into the scene. A
            // successful commit refreshes every draft on the next frame.
            if(result == InspectorDragResult::Committed || result == InspectorDragResult::Cancelled)
            {
                draft = displayedValue(*object.physics, field);
            }
        }

        // Notification opt-in only: the collider stays solid either way.
        bool generateContactEvents = object.physics->generateContactEvents;

        if(InspectorLayout::Checkbox("Generate Contact Events", &generateContactEvents))
        {
            auto edited = *object.physics;
            edited.generateContactEvents = generateContactEvents;
            CommitObjectPhysics(scene, *selection, object.physics, edited);
        }

        // R1.5: moving-solid participation (MovingSolidParticipation.h). Combo indices equal the enum values: Automatic 0, Always 1,
        // Never 2. A Static body never participates; its value is kept (and shown) so switching to Dynamic or Kinematic restores it.
        const bool movable = object.physics->bodyType != Physics::BodyType::Static;
        int participation = static_cast<int>(object.physics->airParticipation);
        ImGui::BeginDisabled(!movable);

        if(InspectorLayout::Combo("AIR Participation", &participation, "Automatic\0Always\0Never\0"))
        {
            auto edited = *object.physics;
            edited.airParticipation = static_cast<Physics::MovingSolidParticipation>(participation);
            CommitObjectPhysics(scene, *selection, object.physics, edited);
        }

        ImGui::EndDisabled();

        if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            ImGui::SetTooltip("Whether this body pushes the air aside while the scene's \"Moving-solid displacement\" (Air window) is on.\n"
                "Automatic: when its longest collider dimension is at least one AIR cell (0.5 m). Always / Never override that.\n"
                "Static bodies never participate.");
        }

        if(!movable)
        {
            InspectorLayout::TextDisabled("AIR participation: Static bodies do not move the air.");
        }
        else if(object.physics->airParticipation == Physics::MovingSolidParticipation::Automatic)
        {
            const Physics::MovingSolidParticipationDecision automatic =
                Physics::ResolveMovingSolidParticipation(true, *object.physics, object.transform.scale);
            InspectorLayout::TextDisabled("Automatic: %s (longest dimension %.2f m)", automatic.participates ? "participates" : "too small",
                automatic.extent);
        }
    }

    if(!m_physicsEditStatus.empty())
    {
        ImGui::TextWrapped("%s", m_physicsEditStatus.c_str());
    }

    ImGui::EndDisabled();
    ImGui::PopID();
    ImGui::PopID();
}


std::optional<Editor::PrimitiveCreationRequest> Editor::TakePrimitiveCreationRequest()
{
    return std::exchange(m_primitiveCreationRequest,std::nullopt);
}

std::optional<Editor::EmptyObjectCreationRequest> Editor::TakeEmptyObjectCreationRequest()
{
    return std::exchange(m_emptyObjectCreationRequest, std::nullopt);
}

std::optional<Editor::CameraObjectCreationRequest> Editor::TakeCameraObjectCreationRequest()
{
    return std::exchange(m_cameraObjectCreationRequest, std::nullopt);
}

void Editor::OnCameraObjectCreationFailed(const std::string& error)
{
    m_meshCreationStatus = "Camera creation rejected: " + error;
    Log::Warning(m_meshCreationStatus);
}

std::optional<Editor::LightObjectCreationRequest> Editor::TakeLightObjectCreationRequest()
{
    return std::exchange(m_lightObjectCreationRequest, std::nullopt);
}

void Editor::OnLightObjectCreationFailed(const std::string& error)
{
    m_meshCreationStatus = "Light creation rejected: " + error;
    Log::Warning(m_meshCreationStatus);
}

std::optional<Editor::ProbeVolumeObjectCreationRequest> Editor::TakeProbeVolumeObjectCreationRequest()
{
    return std::exchange(m_probeVolumeObjectCreationRequest, std::nullopt);
}

void Editor::OnProbeVolumeObjectCreationFailed(const std::string& error)
{
    m_meshCreationStatus = "Probe Volume creation rejected: " + error;
    Log::Warning(m_meshCreationStatus);
}

void Editor::OnEmptyObjectCreationFailed(const std::string& error)
{
    // Shares the viewport creation status line with mesh and primitive creation.
    m_meshCreationStatus = "Empty Object creation rejected: " + error;
    Log::Warning(m_meshCreationStatus);
}

bool Editor::StageStructureHistory(SceneStructureDelta delta, std::optional<std::string> selectionBefore,
    std::optional<std::string> selectionAfter, std::uint64_t operationID, std::string& error)
{
    if(!m_historySession || m_historySession->epoch != m_historyEpoch || HasPendingSceneHistoryOperation() ||
        (delta.removed.empty() && delta.added.empty() && delta.changed.empty()))
    {
        error = "Hierarchy history requires a changed scene and an idle history session.";
        return false;
    }

    auto command = std::make_unique<ObjectDeletion>();
    command->session = *m_historySession;
    command->selectionBefore = std::move(selectionBefore);
    command->selectionAfter = std::move(selectionAfter);
    command->hierarchy = std::move(delta);
    const size_t bytes = ObjectDeletionPayloadBytes(*command) + SceneStructureDeltaPayloadBytes(*command->hierarchy);

    if(bytes > kSceneHistoryPayloadBytes)
    {
        error = "Hierarchy edit exceeds the 4 MiB undo payload limit; scene unchanged.";
        return false;
    }

    m_sceneHistory.reserve(kSceneHistoryCapacity);
    m_stagedDeletionHistory = StagedDeletionHistory{
        SceneHistoryEntry{std::move(command), m_historyEpoch, bytes}, operationID};
    return true;
}

bool Editor::StageHierarchyHistory(const SceneHierarchyEdit& edit,
    std::optional<std::string> selectionBefore, std::optional<std::string> selectionAfter,
    std::uint64_t operationID, std::string& error)
{
    if(!m_historySession || m_historySession->epoch != m_historyEpoch || HasPendingSceneHistoryOperation() ||
        !ValidateSceneDocument(edit.before, &error) || !ValidateSceneDocument(edit.after, &error) ||
        edit.before.id != edit.after.id || SceneHierarchy::SameObjects(edit.before, edit.after))
    {
        error = "Hierarchy history requires a changed valid scene and an idle history session.";
        return false;
    }

    auto command = std::make_unique<ObjectDeletion>();
    command->session = *m_historySession;
    command->selectionBefore = std::move(selectionBefore);
    command->selectionAfter = std::move(selectionAfter);
    command->hierarchy.emplace();

    if(!MakeSceneStructureDelta(edit.before, edit.after, *command->hierarchy, error))
    {
        return false;
    }

    command->hierarchy->bindingSources = edit.bindingSources;
    const size_t bytes = ObjectDeletionPayloadBytes(*command) + SceneStructureDeltaPayloadBytes(*command->hierarchy);

    if(bytes > kSceneHistoryPayloadBytes)
    {
        error = "Hierarchy edit exceeds the 4 MiB undo payload limit; scene unchanged.";
        return false;
    }

    m_sceneHistory.reserve(kSceneHistoryCapacity);
    m_stagedDeletionHistory = StagedDeletionHistory{
        SceneHistoryEntry{std::move(command), m_historyEpoch, bytes}, operationID};
    return true;
}

bool Editor::QueueHierarchyEdit(IDemoScene& scene, SceneHierarchyEdit edit,
    std::optional<std::string> selectionAfter, std::string& error)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession ||
        !CanPreserveSceneHistory(scene, m_historySession->projectIdentity, m_historyEpoch) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation() ||
        HasBlockingMaterialOperation() || m_transformFieldEditing || m_gizmoWasUsing)
    {
        error = "Hierarchy edit requires a stopped scene without pending operations or gestures.";
        return false;
    }

    if(SceneHierarchy::SameObjects(edit.before, edit.after))
    {
        return true;
    }

    const auto selected = SelectedObjectMetadata(*owner);
    HistoryReplayRequest request;
    request.identity = {AllocateSceneHistoryOperationID(), m_historyEpoch, false, selectionAfter};
    request.membership = true;
    request.hierarchy = std::move(edit);

    if(!StageHierarchyHistory(*request.hierarchy, selected ? std::optional<std::string>(selected->objectID) : std::nullopt,
        selectionAfter, request.identity.operationID, error))
    {
        return false;
    }

    m_duplicationRequest = std::move(request);
    return true;
}

bool Editor::QueueHierarchyReparent(IDemoScene& scene, std::string_view objectID, std::string_view parentID,
    bool keepWorld, std::string_view beforeSibling, std::string& error)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    SceneHierarchyEdit edit;

    if(!owner || !owner->m_runtime->CaptureLiveDocument(edit.before, &error) ||
        !SceneHierarchy::Reparent(edit.before, objectID, parentID, keepWorld, beforeSibling, edit.after, error))
    {
        return false;
    }

    const auto selected = SelectedObjectMetadata(*owner);
    return QueueHierarchyEdit(scene, std::move(edit),
        selected ? std::optional<std::string>(selected->objectID) : std::nullopt, error);
}

bool Editor::QueueHierarchyCreation(IDemoScene& scene, SceneObjectDocument object, std::string_view parentID,
    std::string& error)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    SceneHierarchyEdit edit;

    if(!owner || !owner->m_runtime->CaptureLiveDocument(edit.before, &error))
    {
        return false;
    }

    object.parentID = parentID;
    // W5: in a composite World a new entity joins the editing context's level (namespaced id, level root as parent), as
    // mesh and primitive creation do; without it the id belongs to no level of the World.
    owner->m_runtime->ApplyNewEntityPolicy(object);
    edit.after = edit.before;
    auto selection = object.id;
    edit.after.objects.push_back(std::move(object));
    return QueueHierarchyEdit(scene, std::move(edit), std::move(selection), error);
}

bool Editor::PrepareHierarchyDrop(IDemoScene& scene, const HierarchyDropRequest& request,
    SceneHierarchyEdit& edit, std::string& error)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(!owner || owner->IsArchiveActivation() || IsSceneEditingLocked() || !m_historySession ||
        !CanPreserveSceneHistory(scene, m_historySession->projectIdentity, m_historyEpoch) ||
        request.identity != HierarchyDragIdentity{m_historyEpoch, owner->GetRuntimeIdentity(),
            scene.GetScene().GetStructureRevision(), owner->m_runtime->GetHierarchyRevision()} ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation() ||
        m_fileRequest || m_sceneObjectDeletionPending || m_sceneObjectDeletionRequest ||
        m_materialAssignmentRequest || m_meshCreationRequest || m_renameIntent ||
        m_workspace.IsSplitterDragging() || ImGuizmo::IsUsing() || ImGui::GetIO().AppFocusLost)
    {
        error = "Drag belongs to a stale or busy scene.";
        return false;
    }

    SceneHierarchySnapshot snapshot;
    std::string parentID;
    std::string beforeSibling;

    if(!owner->BuildHierarchySnapshot(snapshot, &error) ||
        !ResolveHierarchyDrop(snapshot, request, parentID, beforeSibling, error) ||
        !owner->m_runtime->CaptureLiveDocument(edit.before, &error))
    {
        return false;
    }

    return SceneHierarchy::Reparent(edit.before, request.sourceID, parentID, request.keepWorld,
        beforeSibling, edit.after, error);
}

bool Editor::SubmitHierarchyDrop(IDemoScene& scene, const HierarchyDropRequest& request, std::string& error)
{
    SceneHierarchyEdit edit;

    if(!PrepareHierarchyDrop(scene, request, edit, error))
    {
        return false;
    }

    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    const auto selected = SelectedObjectMetadata(*owner);
    return QueueHierarchyEdit(scene, std::move(edit),
        selected ? std::optional<std::string>(selected->objectID) : std::nullopt, error);
}

bool Editor::QueueHierarchyEmpty(IDemoScene& scene, std::string_view parentID, std::string& error)
{
    try
    {
        const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
        SceneDocument document;

        if(!owner || !owner->m_runtime->CaptureLiveDocument(document, &error))
        {
            return false;
        }

        return QueueHierarchyCreation(scene, PrepareEmptyObject(document), parentID, error);
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

// W5: whether the selection includes a composite World's Local Level node (a level root), which carries only a placement.
bool Editor::IsLevelEditMode(std::string_view levelID) const
{
    const auto found = m_levelEditModes.find(std::string(levelID));
    return found != m_levelEditModes.end() && found->second;
}

std::string Editor::ResolveLevelEditSelection(const FileBackedDemoScene& owner, const std::string& objectID) const
{
    const CompositeWorld* composite = owner.GetCompositeWorld();

    if(!composite || m_levelEditModes.empty())
    {
        return objectID;
    }

    // A Local's entities are "<level>/<id>"; the level node itself is the bare level id and is already the placement.
    for(const auto& level : composite->levels)
    {
        const bool ownedByLevel = objectID.size() > level.id.size() && objectID.starts_with(level.id) &&
            objectID[level.id.size()] == '/';

        if(ownedByLevel && IsLevelEditMode(level.id))
        {
            return level.id;
        }
    }

    return objectID;
}

void Editor::SetLevelEditMode(const IDemoScene& scene, const std::string& levelID, bool levelEdit)
{
    // Never while a gizmo drag is in progress: the drag's target must not change under it.
    if(ImGuizmo::IsUsing() || m_gizmoWasUsing)
    {
        return;
    }

    if(!levelEdit)
    {
        // Back to Object Edit: the current selection (possibly the level node) stays valid as it is.
        m_levelEditModes.erase(levelID);
        return;
    }

    m_levelEditModes[levelID] = true;
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(!owner)
    {
        return;
    }

    // Selected entities of this Local become its level node (once), so the gizmo can only move the placement.
    std::vector<SelectedObjectIdentity> remapped;
    bool changed = false;

    for(auto identity : m_orderedSelection)
    {
        const std::string target = ResolveLevelEditSelection(*owner, identity.objectID);

        if(target != identity.objectID)
        {
            identity.objectID = target;
            changed = true;
        }

        const bool duplicate = std::ranges::any_of(remapped, [&](const SelectedObjectIdentity& kept)
        {
            return !kept.objectID.empty() && kept.objectID == identity.objectID;
        });

        if(!duplicate)
        {
            remapped.push_back(std::move(identity));
        }
    }

    if(changed)
    {
        m_orderedSelection = std::move(remapped);
        m_selectedObject = InvalidObjectSelection;
        RefreshSceneSelection(scene);
        m_objectInspectionRequested = true;
    }
}

bool Editor::SelectionIncludesLevelRoot(const IDemoScene& scene) const
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    const CompositeWorld* composite = owner ? owner->GetCompositeWorld() : nullptr;

    if(!composite || !owner->m_runtime)
    {
        return false;
    }

    // Editor speed P7: the World's levels are few; each is looked up by id instead of testing every object against the
    // selection (objects x selection).
    const auto& mapping = owner->m_runtime->GetObjectMapping().idToRuntimeIndex;
    const auto& sortedSelection = SortedSelection();

    for(const CompositeWorld::Level& level : composite->levels)
    {
        const auto found = mapping.find(level.id);

        if(found == mapping.end())
        {
            continue;
        }

        const size_t index = found->second;

        if(index == m_selectedObject || std::binary_search(sortedSelection.begin(), sortedSelection.end(), index))
        {
            return true;
        }
    }

    return false;
}

const std::vector<size_t>& Editor::SortedSelection() const
{
    if(m_sortedSelectionSource != m_selectedObjects)
    {
        m_sortedSelectionSource = m_selectedObjects;
        m_sortedSelection = m_selectedObjects;
        std::sort(m_sortedSelection.begin(), m_sortedSelection.end());
    }

    return m_sortedSelection;
}

bool Editor::InspectSelection(const FileBackedDemoScene& owner, SceneObjectMetadata& metadata, SceneObjectDocument& object) const
{
    auto& cache = m_inspectionCache;
    const bool current = cache.frame == ImGui::GetFrameCount() && cache.selection == m_selectedObject &&
        cache.runtime == owner.m_runtime.get() && cache.runtimeIdentity == owner.GetRuntimeIdentity() &&
        cache.structureRevision == owner.GetScene().GetStructureRevision() && cache.historySize == m_sceneHistory.size() &&
        cache.historyCursor == m_historyCursor && cache.historyEpoch == m_historyEpoch;

    if(!current)
    {
        cache.frame = ImGui::GetFrameCount();
        cache.selection = m_selectedObject;
        cache.runtime = owner.m_runtime.get();
        cache.runtimeIdentity = owner.GetRuntimeIdentity();
        cache.structureRevision = owner.GetScene().GetStructureRevision();
        cache.historySize = m_sceneHistory.size();
        cache.historyCursor = m_historyCursor;
        cache.historyEpoch = m_historyEpoch;
        cache.succeeded = owner.InspectSelectedObject(m_selectedObject, cache.metadata, cache.object);
    }

    if(!cache.succeeded)
    {
        return false;
    }

    metadata = cache.metadata;
    object = cache.object;
    return true;
}

std::optional<SceneObjectMetadata> Editor::SelectedObjectMetadata(const FileBackedDemoScene& owner) const
{
    SceneObjectMetadata metadata;
    SceneObjectDocument object;

    if(!InspectSelection(owner, metadata, object))
    {
        return std::nullopt;
    }

    return metadata;
}
