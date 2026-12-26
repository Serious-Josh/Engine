#include "Editor/Editor.h"
#include "Editor/InspectorLayout.h"

#include "assets/ProjectAssetRegistry.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Scene/StreamingComponents.h"

#include "imgui.h"

#include <algorithm>

namespace
{
struct Edit
{
    // The shown value changed (a slider may still be held).
    bool changed = false;
    // The change is complete and becomes one undo step.
    bool finished = false;

    void Add(bool itemChanged)
    {
        changed |= itemChanged;
        finished |= ImGui::IsItemDeactivatedAfterEdit();
    }

    void AddInstant(bool itemChanged)
    {
        changed |= itemChanged;
        finished |= itemChanged;
    }
};

void DrawSource(StreamingSourceComponent& source, Edit& edit)
{
    edit.AddInstant(InspectorLayout::Checkbox("Enabled", &source.enabled));
    ImGui::SetItemTooltip("While the game runs, the World's Local Levels load and activate around this object.");
    edit.Add(InspectorLayout::DragFloat("Distance scale", &source.distanceScale, 0.01f, 0.01f, StreamingSourceComponent::MaximumDistanceScale, "%.2f"));
    ImGui::SetItemTooltip("Multiplies every level's load and activation distances for this source.");
    edit.Add(InspectorLayout::DragFloat("Look-ahead (s)", &source.predictSeconds, 0.05f, 0.0f, StreamingSourceComponent::MaximumPredictSeconds, "%.2f"));
    ImGui::SetItemTooltip("Levels near the place it will reach in this many seconds load too.");
    edit.Add(InspectorLayout::InputInt("Priority", &source.priority));
    edit.AddInstant(InspectorLayout::Checkbox("Triggers crossings", &source.drivesCrossings));
    edit.AddInstant(InspectorLayout::Checkbox("Decides the environment", &source.drivesEnvironment));
    ImGui::SetItemTooltip("The sky, fog and exposure follow the level this source is in.");
}

void DrawSaveState(SaveStateComponent& state, Edit& edit)
{
    int policy = static_cast<int>(state.policy);
    const char* names[] = {"Save", "Session", "Reset"};

    if(InspectorLayout::Combo("Changes are kept", &policy, names, IM_ARRAYSIZE(names)))
    {
        state.policy = static_cast<SaveStateComponent::Policy>(policy);
        edit.AddInstant(true);
    }

    ImGui::SetItemTooltip("What the game remembers of this object when its level unloads: that it moved, changed or was destroyed.\n"
        "Save: in saved games too (as without this component).\n"
        "Session: until the game ends.\n"
        "Reset: nothing; it is as authored whenever its level loads.");
}

void DrawCrossing(StreamingCrossingComponent& crossing, const LevelChoices& choices, Edit& edit)
{
    edit.AddInstant(InspectorLayout::Checkbox("Enabled", &crossing.enabled));
    ImGui::SetItemTooltip("When a Streaming Source that triggers crossings enters the box, the levels under Load are loaded and those under\n"
        "Unload are unloaded. They stay that way until a source enters another crossing; leaving the box does nothing.");
    edit.Add(InspectorLayout::DragFloat3("Box size (m)", crossing.size.data(), 0.05f, 0.01f, StreamingCrossingComponent::MaximumSize, "%.2f"));
    int wanted = static_cast<int>(crossing.wanted);
    const char* names[] = {"Loaded", "Active"};

    const auto list = [&](const char* title, const char* tooltip, std::vector<std::string>& levels, std::vector<std::string>& other)
    {
        if(DrawLevelList(title, tooltip, levels, choices))
        {
            // A level is in one of the two.
            std::erase_if(other, [&levels](const std::string& level) { return std::ranges::find(levels, level) != levels.end(); });
            edit.AddInstant(true);
        }
    };
    list("Load", "Entering the box loads these.", crossing.load, crossing.unload);

    if(InspectorLayout::Combo("Loads them as", &wanted, names, IM_ARRAYSIZE(names)))
    {
        crossing.wanted = static_cast<StreamingCrossingComponent::Wanted>(wanted);
        edit.AddInstant(true);
    }

    ImGui::SetItemTooltip("Loaded: visible. Active: its physics and scripts run too.");
    list("Unload", "Entering the box unloads these. A level that is always loaded, or that a script asked for, stays.", crossing.unload, crossing.load);
}
}

bool Editor::CommitObjectStreaming(IDemoScene& scene, const SceneObjectMetadata& selection, const SceneEcs::ComponentValue& before,
    const SceneEcs::ComponentValue& after)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession || !RenameSessionMatches(scene, *m_historySession) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation())
    {
        m_streamingEditStatus = "Streaming authoring requires a stopped scene without pending edits.";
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
        // Reserve before mutation; appending the accepted command is noexcept.
        m_sceneHistory.reserve(kSceneHistoryCapacity);

        if(!owner->SetObjectStreaming(selection, before, after, &m_streamingEditStatus))
        {
            return false;
        }

        AppendSceneHistoryEntry(std::move(entry));
        m_streamingEditStatus.clear();
        return true;
    }
    catch(const std::exception& exception)
    {
        m_streamingEditStatus = exception.what();
        return false;
    }
}

void Editor::DrawObjectStreamingControls(IDemoScene& scene, const ProjectAssetRegistry& registry)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    std::optional<SceneObjectMetadata> selection(std::in_place);
    SceneObjectDocument object;

    if(!owner || !InspectSelection(*owner, *selection, object) || 
        (!object.streamingSource && !object.streamingCrossing && !object.saveState))
    {
        m_streamingDraft.reset();
        return;
    }

    if(m_streamingDraftObject != selection->objectID)
    {
        m_streamingDraft.reset();
        m_streamingDraftObject = selection->objectID;
        m_streamingEditStatus.clear();
    }

    const bool blocked = !ResolveComponentEditTarget(scene, *selection);

    const auto section = [&](const char* title, const auto& current, auto&& draw)
    {
        using Value = std::remove_cvref_t<decltype(current)>;

        if(!current)
        {
            return;
        }

        ImGui::PushID(title);
        ImGui::PushID(selection->objectID.c_str());
        ImGui::Separator();
        InspectorLayout::TextUnformatted(title);
        ImGui::SameLine();
        ImGui::BeginDisabled(blocked);
        const bool remove = InspectorLayout::SmallButton("Remove");
        const Value* draft = m_streamingDraft ? std::get_if<Value>(&*m_streamingDraft) : nullptr;
        Value edited = draft ? *draft : current;
        Edit edit;
        draw(*edited, edit);
        ImGui::EndDisabled();
        ImGui::PopID();
        ImGui::PopID();

        if(blocked)
        {
            return;
        }

        if(remove)
        {
            m_streamingDraft.reset();
            CommitObjectStreaming(scene, *selection, current, Value{});
        }
        else if(edit.finished)
        {
            m_streamingDraft.reset();
            CommitObjectStreaming(scene, *selection, current, edited);
        }
        else if(edit.changed)
        {
            m_streamingDraft = edited;
        }
    };

    section("Streaming Source", object.streamingSource, [&](StreamingSourceComponent& source, Edit& edit) { DrawSource(source, edit); });
    section("Streaming Crossing", object.streamingCrossing, [&](StreamingCrossingComponent& crossing, Edit& edit)
    {
        DrawCrossing(crossing, {owner->GetCompositeWorld(), &registry}, edit);
    });
    section("Save State", object.saveState, [&](SaveStateComponent& state, Edit& edit) { DrawSaveState(state, edit); });

    if(!m_streamingEditStatus.empty())
    {
        InspectorLayout::TextLine("%s", m_streamingEditStatus.c_str());
    }
}
