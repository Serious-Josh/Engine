#include "Editor/Editor.h"
#include "Editor/InspectorLayout.h"
#include "Editor/PostProcessControls.h"
#include "DemoContent/FileBackedDemoScene.h"

#include <imgui.h>

// Post processing (build/postfx): the Post Volume Inspector and the Scene Inspector's Post Processing section (the level's look).

bool Editor::CommitObjectPostVolume(IDemoScene& scene, const SceneObjectMetadata& selection,
    const std::optional<PostVolumeComponent>& before, const std::optional<PostVolumeComponent>& after)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession || !RenameSessionMatches(scene, *m_historySession) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation())
    {
        m_postVolumeEditStatus = "Post Volume authoring requires a stopped scene without pending edits.";
        return false;
    }

    if(before == after)
    {
        return true;
    }

    if(after && !PostProcessSettings::ValidateVolume(*after, &m_postVolumeEditStatus))
    {
        m_postVolumeEditStatus += " The authored value was preserved.";
        return false;
    }

    try
    {
        auto command = MakeComponentChange({{selection.objectID, before, after}});
        const size_t bytes = ComponentChangePayloadBytes(*command);
        SceneHistoryEntry entry{std::move(command), m_historyEpoch, bytes};
        // Reserve before mutation; appending the accepted command is noexcept.
        m_sceneHistory.reserve(kSceneHistoryCapacity);

        if(!owner->SetObjectPostVolume(selection, before, after, &m_postVolumeEditStatus))
        {
            return false;
        }

        AppendSceneHistoryEntry(std::move(entry));
        m_postVolumeEditStatus.clear();
        return true;
    }
    catch(const std::exception& exception)
    {
        m_postVolumeEditStatus = exception.what();
        return false;
    }
}

void Editor::DrawObjectPostVolumeControls(IDemoScene& scene)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    SceneObjectMetadata selection;
    SceneObjectDocument object;

    if(!owner || !InspectSelection(*owner, selection, object) || !object.postVolume)
    {
        return;
    }

    const bool blocked = !ResolveComponentEditTarget(scene, selection);
    const PostVolumeComponent& current = *object.postVolume;
    PostVolumeComponent edited = current;

    ImGui::PushID("PostVolume");
    ImGui::PushID(selection.objectID.c_str());
    ImGui::Separator();
    InspectorLayout::TextUnformatted("Post Volume");
    ImGui::SameLine();
    ImGui::BeginDisabled(blocked);
    const bool remove = InspectorLayout::SmallButton("Remove");
    const bool finished = PostProcessControls::DrawVolume(edited);
    ImGui::EndDisabled();
    ImGui::PopID();
    ImGui::PopID();

    if(!blocked)
    {
        if(remove)
        {
            CommitObjectPostVolume(scene, selection, current, std::nullopt);
        }
        else if(finished && edited != current)
        {
            CommitObjectPostVolume(scene, selection, current, edited);
        }
    }

    if(!m_postVolumeEditStatus.empty())
    {
        InspectorLayout::TextLine("%s", m_postVolumeEditStatus.c_str());
    }
}

// PP3: Render Options (the object's motion blur opt-out); one history entry per change, replayed as every component change.
bool Editor::CommitObjectRenderOptions(IDemoScene& scene, const SceneObjectMetadata& selection,
    const std::optional<RenderOptionsComponent>& before, const std::optional<RenderOptionsComponent>& after)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession || !RenameSessionMatches(scene, *m_historySession) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation())
    {
        m_renderOptionsEditStatus = "Render Options can be edited in a stopped scene without pending edits.";
        return false;
    }

    if(before == after)
    {
        return true;
    }

    try
    {
        auto command = MakeComponentChange({{selection.objectID, before, after}});
        const size_t bytes = ComponentChangePayloadBytes(*command);
        SceneHistoryEntry entry{std::move(command), m_historyEpoch, bytes};
        m_sceneHistory.reserve(kSceneHistoryCapacity);
        const FileSceneRuntime::ComponentEditRequest request{&selection, selection.objectID, before, after};

        if(!owner->EditObjectComponents({&request, 1}, &m_renderOptionsEditStatus))
        {
            return false;
        }

        AppendSceneHistoryEntry(std::move(entry));
        m_renderOptionsEditStatus.clear();
        return true;
    }
    catch(const std::exception& exception)
    {
        m_renderOptionsEditStatus = exception.what();
        return false;
    }
}

void Editor::DrawObjectRenderOptionsControls(IDemoScene& scene)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    SceneObjectMetadata selection;
    SceneObjectDocument object;

    if(!owner || !InspectSelection(*owner, selection, object) || !object.renderOptions)
    {
        return;
    }

    const bool blocked = !ResolveComponentEditTarget(scene, selection);
    const RenderOptionsComponent& current = *object.renderOptions;
    RenderOptionsComponent edited = current;

    ImGui::PushID("RenderOptions");
    ImGui::PushID(selection.objectID.c_str());
    ImGui::Separator();
    InspectorLayout::TextUnformatted("Render Options");
    ImGui::SameLine();
    ImGui::BeginDisabled(blocked);
    const bool remove = InspectorLayout::SmallButton("Remove");
    const bool changed = InspectorLayout::Checkbox("Motion Blur", &edited.motionBlur);

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Off: this object never blurs with motion (a camera's Motion Blur still blurs everything else).\n"
            "For objects that move with the camera, such as a held item or a vehicle's interior.");
    }

    ImGui::EndDisabled();
    ImGui::PopID();
    ImGui::PopID();

    if(!blocked)
    {
        if(remove)
        {
            CommitObjectRenderOptions(scene, selection, current, std::nullopt);
        }
        else if(changed && edited != current)
        {
            CommitObjectRenderOptions(scene, selection, current, edited);
        }
    }

    if(!m_renderOptionsEditStatus.empty())
    {
        InspectorLayout::TextLine("%s", m_renderOptionsEditStatus.c_str());
    }
}

size_t Editor::PostLookEditPayloadBytes(const PostLookEdit& edit)
{
    const auto pathBytes = [](const std::filesystem::path& path) { return path.native().capacity() * sizeof(std::filesystem::path::value_type); };
    const auto lookBytes = [](const std::optional<PostLook>& look) { return look ? look->grade.lut.capacity() : size_t{0}; };
    return sizeof(SceneHistoryEntry) + sizeof(PostLookEdit) + edit.session.sceneIdentity.capacity() +
        pathBytes(edit.session.projectIdentity) + pathBytes(edit.session.scenePath) + lookBytes(edit.before) + lookBytes(edit.after);
}

// One history entry for the level's own look, as CommitEnvironmentalHaze: the first edit of a level without one stores it; undo
// returns the level to the project's look (or its World's).
bool Editor::CommitScenePostLook(IDemoScene& scene, const std::optional<PostLook>& before, const std::optional<PostLook>& after,
    std::string* error)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession || !RenameSessionMatches(scene, *m_historySession) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation())
    {
        if(error)
        {
            *error = "The level's look can be changed in a stopped scene without pending edits.";
        }

        return false;
    }

    if(before == after)
    {
        return true;
    }

    if(after && !PostProcessSettings::ValidateLook(*after, error))
    {
        return false;
    }

    try
    {
        auto command = std::make_unique<PostLookEdit>(PostLookEdit{*m_historySession, before, after});
        const size_t payload = PostLookEditPayloadBytes(*command);
        SceneHistoryEntry entry{std::move(command), m_historyEpoch, payload};
        m_sceneHistory.reserve(kSceneHistoryCapacity);

        if(!owner->SetScenePostLook(before, after, error))
        {
            return false;
        }

        AppendSceneHistoryEntry(std::move(entry));
        return true;
    }
    catch(const std::exception& exception)
    {
        if(error)
        {
            *error = exception.what();
        }

        return false;
    }
}

bool Editor::ReplayScenePostLook(IDemoScene& scene, const PostLookEdit& edit, bool redo, std::string& error)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!owner || !RenameSessionMatches(scene, edit.session))
    {
        error = "Post processing replay belongs to a stale scene session.";
        return false;
    }

    return owner->SetScenePostLook(redo ? edit.before : edit.after, redo ? edit.after : edit.before, &error);
}

// The Scene Inspector's Post Processing section: the level's own look (bloom, glare, halation, ghosts, grade). Without one the level
// shows the project's look (Project Settings > Rendering > Post Processing), or its World's.
void Editor::DrawScenePostLookControls(IDemoScene& scene)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    const auto sceneSettings = owner && owner->m_runtime && !owner->IsArchiveActivation() ? owner->m_runtime->GetSceneSettings() : nullptr;
    const SceneDocument* document = sceneSettings.get();

    if(!InspectorLayout::CollapsingHeader("Post Processing"))
    {
        return;
    }

    if(document == nullptr)
    {
        InspectorLayout::TextDisabled("Open a project scene to edit its look.");
        return;
    }

    const std::optional<PostLook> stored = document->postLook;
    const bool editable = !IsSceneEditingLocked() && m_gameState == GameState::Editing;
    std::optional<PostLook> edited = stored;
    bool commit = false;
    ImGui::PushID("ScenePostLook");
    ImGui::BeginDisabled(!editable);
    bool own = stored.has_value();

    if(InspectorLayout::Checkbox("Level Look", &own))
    {
        // The level's own look starts from the one it shows now.
        edited = own ? std::optional<PostLook>(owner->GetEffectivePostLook().value_or(PostLook{})) : std::nullopt;
        commit = true;
    }

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("This level's own look (bloom, sun glare, halation, ghosts, color grade). Off: the project's look\n"
            "(Project Settings > Rendering > Post Processing), or its World's. Post Volumes blend over either; camera effects\n"
            "(depth of field, motion blur, vignette, grain...) are on each Camera.");
    }

    if(edited && !commit)
    {
        commit = PostProcessControls::DrawLook(*edited, true);
    }

    ImGui::EndDisabled();

    if(!m_scenePostLookStatus.empty())
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", m_scenePostLookStatus.c_str());
    }

    // DaVinci Resolve round trip (ColorGrading.h): the viewport's next frame, exposed, as Engine log TIFF + identity .cube.
    if(InspectorLayout::Button("Export grading frame"))
    {
        m_gradingFrameExportRequested = true;
    }

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Writes the viewport's frame, exposed and before tone mapping, to the project's Grading folder as a\n"
            "16-bit TIFF in Engine log (Rec.2020) with an identity .cube. Grade it in DaVinci Resolve, export a 3D .cube\n"
            "and set it as the grade's LUT.");
    }

    if(!m_gradingFrameExportStatus.empty())
    {
        InspectorLayout::TextLine("%s", m_gradingFrameExportStatus.c_str());
    }

    ImGui::PopID();

    if(commit && editable && edited != stored)
    {
        std::string error;
        m_scenePostLookStatus = CommitScenePostLook(scene, stored, edited, &error) ? std::string{} : error;
    }
}
