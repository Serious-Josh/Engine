// The World window (Level > World): how the open World streams, its Local Levels and their settings; and the streaming overlay in the
// viewport.
#include "Editor/Editor.h"
#include "Editor/InspectorLayout.h"

#include "DemoContent/FileBackedDemoScene.h"
#include "Editor/HierarchyDragPayload.h"
#include "Editor/ViewportLineClip.h"
#include "assets/ProjectAssetRegistry.h"
#include "Math/Matrix4.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"

#include <imgui.h>
#include <ImGuizmo.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstring>
#include <format>
#include <numbers>

namespace
{
using LevelStreaming::LevelState;

// Grey not loaded, yellow on its way, blue shown, green simulating, red failed.
ImU32 StateColor(const LevelStreamingView::Level& level)
{
    if(level.report.failures > 0 && level.state == LevelState::Unloaded)
    {
        return IM_COL32(240, 90, 80, 255);
    }

    switch(level.state)
    {
    case LevelState::Unloaded:
        return IM_COL32(150, 150, 150, 255);
    case LevelState::Revealed:
        return IM_COL32(90, 160, 255, 255);
    case LevelState::Active:
        return IM_COL32(110, 220, 110, 255);
    default:
        return IM_COL32(245, 205, 80, 255);
    }
}

const char* ClaimName(SceneLevels::ClaimKind kind)
{
    switch(kind)
    {
    case SceneLevels::ClaimKind::Spatial: return "near";
    case SceneLevels::ClaimKind::Crossing: return "crossing";
    case SceneLevels::ClaimKind::Manual: return "asked for by";
    case SceneLevels::ClaimKind::AlwaysLoaded: return "always loaded:";
    case SceneLevels::ClaimKind::AlwaysActive: return "always active:";
    case SceneLevels::ClaimKind::Blocking: return "waited for by";
    case SceneLevels::ClaimKind::Editor: return "kept loaded in the";
    case SceneLevels::ClaimKind::DirtyPin: return "pinned:";
    case SceneLevels::ClaimKind::Start: return "start level of the";
    }

    return "?";
}

std::string Reasons(const LevelStreamingView::Level& level)
{
    std::string text = level.claims.empty() ? "Nothing keeps it loaded." : "Why it is loaded:";

    for(const SceneLevels::LevelClaim& claim : level.claims)
    {
        text += std::format("\n  {} {} ({})", ClaimName(claim.kind), claim.owner, SceneLevels::LevelStateName(claim.wanted));
    }

    if(level.report.waitsForMemory)
    {
        text += "\nWaiting for video memory.";
    }

    if(!level.refusal.empty())
    {
        text += "\nCannot unload: " + level.refusal;
    }

    if(!level.report.error.empty())
    {
        text += "\nLast failure: " + level.report.error;
    }

    return text;
}
}

std::string LevelChoices::Name(const std::string& levelID) const
{
    if(world)
    {
        const auto found = std::ranges::find(world->levels, levelID, &CompositeWorld::Level::id);
        return found != world->levels.end() ? found->name : "Not in this World: " + levelID;
    }

    const auto id = AssetID::Parse(levelID);
    const AssetRecord* record = id && registry ? registry->Find(*id) : nullptr;
    return record ? record->relativePath.stem().string() : "Missing: " + levelID;
}

void LevelChoices::ForEach(const std::function<void(const std::string& levelID, const std::string& name)>& visit) const
{
    if(world)
    {
        for(const CompositeWorld::Level& level : world->levels)
        {
            visit(level.id, level.name);
        }

        return;
    }

    if(!registry)
    {
        return;
    }

    for(const AssetRecord& record : registry->GetRecords())
    {
        if(record.type == AssetType::Scene)
        {
            visit(record.id.ToString(), record.relativePath.stem().string());
        }
    }
}

bool DrawLevelList(const char* title, const char* tooltip, std::vector<std::string>& levels, const LevelChoices& choices)
{
    ImGui::PushID(title);
    InspectorLayout::TextUnformatted(title);
    ImGui::SetItemTooltip("%s", tooltip);
    const float remove = ImGui::GetFrameHeight();
    const auto listed = [&levels](const std::string& level) { return std::ranges::find(levels, level) != levels.end(); };
    std::optional<std::pair<std::size_t, std::string>> chosen;
    std::optional<std::size_t> removed;

    for(std::size_t slot = 0; slot <= levels.size(); ++slot)
    {
        const bool empty = slot == levels.size();
        ImGui::PushID(static_cast<int>(slot));
        ImGui::SetNextItemWidth(-(remove + ImGui::GetStyle().ItemSpacing.x));

        if(InspectorLayout::BeginCombo("##level", empty ? "Drop a Local Level here" : choices.Name(levels[slot]).c_str()))
        {
            choices.ForEach([&](const std::string& level, const std::string& name)
            {
                if(listed(level))
                {
                    return;
                }

                ImGui::PushID(level.c_str());

                if(ImGui::Selectable(name.c_str()))
                {
                    chosen.emplace(slot, level);
                }

                ImGui::PopID();
            });
            ImGui::EndCombo();
        }

        if(ImGui::BeginDragDropTarget())
        {
            // Only a Local Level's node is accepted; its object ID is the level's.
            const ImGuiPayload* payload = ImGui::GetDragDropPayload();
            std::string level;

            if(payload && payload->IsDataType(HierarchyDragPayloadType) && payload->DataSize > static_cast<int>(sizeof(HierarchyDragPayload)))
            {
                const char* text = static_cast<const char*>(payload->Data) + sizeof(HierarchyDragPayload);
                level.assign(text, strnlen(text, static_cast<std::size_t>(payload->DataSize) - sizeof(HierarchyDragPayload)));
            }

            const bool known = choices.world && !listed(level) &&
                std::ranges::find(choices.world->levels, level, &CompositeWorld::Level::id) != choices.world->levels.end();

            if(known && ImGui::AcceptDragDropPayload(HierarchyDragPayloadType))
            {
                chosen.emplace(slot, level);
            }

            ImGui::EndDragDropTarget();
        }

        if(!empty)
        {
            ImGui::SameLine();

            if(InspectorLayout::Button("x", ImVec2(remove, 0.0f)))
            {
                removed = slot;
            }
        }

        ImGui::PopID();
    }

    ImGui::PopID();

    if(chosen)
    {
        levels.resize((std::max)(levels.size(), chosen->first + 1));
        levels[chosen->first] = std::move(chosen->second);
    }
    else if(removed)
    {
        levels.erase(levels.begin() + static_cast<std::ptrdiff_t>(*removed));
    }

    return chosen || removed;
}

bool Editor::IsEditInProgress() const
{
    return ImGui::GetCurrentContext() && (ImGuizmo::IsUsing() || m_gizmoWasUsing || m_transformFieldEditing || ImGui::IsAnyItemActive() ||
        HasPendingSceneHistoryOperation());
}

void Editor::AcceptSlotGrowth(const FileBackedDemoScene& owner, std::uint64_t previousRevision)
{
    if(m_historySession && m_historyStructureRevision == previousRevision && m_historyRuntimeIdentity == owner.GetRuntimeIdentity())
    {
        m_historyStructureRevision = owner.GetScene().GetStructureRevision();
    }
}

void Editor::AcceptLevelStreaming(const FileBackedDemoScene& owner, std::uint64_t previousRevision, std::string_view unloadedLevelID)
{
    const std::uint64_t revision = owner.GetScene().GetStructureRevision();

    // Anything else that changed the structure still clears the history (UpdateSceneHistorySession).
    if(!m_historySession || revision == previousRevision || m_historyStructureRevision != previousRevision ||
        m_historyRuntimeIdentity != owner.GetRuntimeIdentity())
    {
        return;
    }

    m_historyStructureRevision = revision;

    const auto erase = [this](std::size_t index)
    {
        m_historyPayloadBytes -= m_sceneHistory[index].payloadBytes;
        m_sceneHistory.erase(m_sceneHistory.begin() + static_cast<std::ptrdiff_t>(index));
        m_historyCursor -= index < m_historyCursor ? 1 : 0;
    };

    // Undo stops at an entry that no longer applies, and so does redo: what lies beyond them is unreachable.
    const auto positional = [](const SceneHistoryEntry& entry)
    {
        return std::holds_alternative<std::unique_ptr<ObjectDeletion>>(entry.command) ||
            std::holds_alternative<std::unique_ptr<ReorderObjects>>(entry.command);
    };

    for(std::size_t index = m_historyCursor; index < m_sceneHistory.size(); ++index)
    {
        if(positional(m_sceneHistory[index]))
        {
            while(m_sceneHistory.size() > index)
            {
                erase(m_sceneHistory.size() - 1);
            }
        }
    }

    for(std::size_t index = m_historyCursor; index-- > 0;)
    {
        if(positional(m_sceneHistory[index]))
        {
            for(std::size_t count = index + 1; count-- > 0;)
            {
                erase(0);
            }

            break;
        }
    }

    if(unloadedLevelID.empty())
    {
        return;
    }

    const std::string prefix = CompositeWorld::RuntimeID(unloadedLevelID, "");
    const auto leaves = [&prefix](const std::string& objectID)
    {
        return objectID.starts_with(prefix);
    };
    const auto transformLeaves = [&leaves](const TransformEdit& edit)
    {
        const auto* target = std::get_if<PersistentHistoryTarget>(&edit.target);
        return target && leaves(target->objectID);
    };

    for(std::size_t index = m_sceneHistory.size(); index-- > 0;)
    {
        const SceneHistoryCommand& command = m_sceneHistory[index].command;
        bool gone = false;

        if(const auto* change = std::get_if<std::unique_ptr<ComponentChange>>(&command))
        {
            gone = std::ranges::any_of((*change)->items, leaves, &ComponentChange::Item::objectID);
        }
        else if(const auto* transform = std::get_if<TransformEdit>(&command))
        {
            gone = transformLeaves(*transform);
        }
        else if(const auto* group = std::get_if<std::unique_ptr<GroupTransformEdit>>(&command))
        {
            gone = std::ranges::any_of((*group)->edits, transformLeaves);
        }
        else if(const auto* rename = std::get_if<std::unique_ptr<RenameObject>>(&command))
        {
            gone = leaves((*rename)->objectID);
        }
        else if(const auto* bindings = std::get_if<std::unique_ptr<MaterialBindingsEdit>>(&command))
        {
            gone = leaves((*bindings)->objectID);
        }

        if(gone)
        {
            erase(index);
        }
    }
}

void Editor::DrawLevelStreaming(const CompositeWorld& composite)
{
    const LevelStreamingView* view = m_levelStreamingView;
    m_levelStreamingViewUsed = true;

    if(!view || view->levels.size() != composite.levels.size())
    {
        InspectorLayout::TextDisabled("Streaming starts when the World has opened.");
        return;
    }

    using Kind = LevelStreamingRequest::Kind;
    const auto request = [this](Kind kind, std::size_t level, bool enabled = true)
    {
        m_levelStreamingRequests.push_back({kind, level, enabled, {}});
    };
    ImGui::BeginDisabled(IsSceneEditingLocked());
    WorldStreamingSettings world = composite.streaming;
    bool worldChanged = InspectorLayout::Checkbox("Stream by distance", &world.byDistance);
    ImGui::SetItemTooltip("On: in the game a Local Level loads as a Streaming Source comes near it, by the level's distances.\n"
        "Off: the game starts with the start levels below.\n"
        "Either way, a level that a Streaming Crossing names loads only through crossings. Saved with the World.");

    if(!world.byDistance)
    {
        worldChanged |= DrawLevelList("Start levels", "Loaded and active when the game starts, until a Streaming Crossing unloads them.\n"
            "Without any, the level the game starts in is loaded.", world.startLevels, {&composite, nullptr});
    }

    if(worldChanged)
    {
        LevelStreamingRequest change;
        change.kind = Kind::World;
        change.world = std::move(world);
        m_levelStreamingRequests.push_back(std::move(change));
        m_compositeDirtyCountdown = 0;
    }

    ImGui::Separator();
    const bool around = view->aroundCamera;
    bool aroundEdit = around;

    if(InspectorLayout::Checkbox("Stream around camera", &aroundEdit))
    {
        request(Kind::StreamAroundCamera, 0, aroundEdit);
    }

    ImGui::SetItemTooltip("On: the Editor camera stands in for the player, so levels load and unload here as they do in the game.\n"
        "Off: exactly the ones ticked below are loaded. Remembered for you only, not in the project.");
    InspectorLayout::Checkbox("Show bounds", &m_showLevelStreamingOverlay);
    ImGui::SetItemTooltip("Draws every level's box in the color of its state, and every Streaming Crossing's in pink with the levels it loads\n"
        "and unloads. A selected crossing is drawn without this too.");
    ImGui::SameLine();

    if(InspectorLayout::Button("World map"))
    {
        m_worldMap.open = true;
    }

    InspectorLayout::TextDisabled("In flight %zu; last frame %.2f of %.0f ms", view->queued, view->lastCommitMilliseconds,
        view->commitBudgetMilliseconds);

    ImGui::BeginDisabled(IsVoxelBakeRunning());

    if(InspectorLayout::SmallButton("Bake voxels"))
    {
        RequestVoxelBake();
    }

    ImGui::SetItemTooltip("What air flow knows of the World's walls, in one bake for the World and its Local Levels, from the saved files.\n"
        "Only what changed is baked again.");
    ImGui::EndDisabled();
    ImGui::SameLine();
    DrawWorldVoxelStatus();

    InspectorLayout::TextUnformatted("Distant stand-ins:");
    ImGui::SameLine();

    if(view->baking)
    {
        if(InspectorLayout::SmallButton("Cancel bake"))
        {
            request(Kind::CancelBake, 0);
        }
    }
    else
    {
        if(InspectorLayout::SmallButton("Bake"))
        {
            request(Kind::BakeOutdated, 0);
        }

        ImGui::SetItemTooltip("Makes the simple mesh shown in place of each level that is not loaded, from the saved files.\n"
            "Levels that have not changed since their last bake are left alone.");
        ImGui::SameLine();

        if(InspectorLayout::SmallButton("Bake all again"))
        {
            request(Kind::BakeAll, 0);
        }

        ImGui::SameLine();

        if(InspectorLayout::SmallButton("Check"))
        {
            request(Kind::CheckBakes, 0);
            RequestVoxelStatus();
        }

        ImGui::SetItemTooltip("Finds the levels that changed since their last bake.");
    }

    // A level selected in the Hierarchy is shown here too.
    const std::string hierarchyLevel = m_orderedSelection.size() == 1 ? m_orderedSelection.front().objectID : std::string();

    if(hierarchyLevel != m_worldWindowFollows)
    {
        m_worldWindowFollows = hierarchyLevel;

        if(std::ranges::find(composite.levels, hierarchyLevel, &CompositeWorld::Level::id) != composite.levels.end())
        {
            m_worldMap.selected = hierarchyLevel;
        }
    }

    constexpr std::size_t MostRows = 12;
    const float height = ImGui::GetFrameHeightWithSpacing() * static_cast<float>((std::min)(view->levels.size(), MostRows) + 1) +
        ImGui::GetStyle().CellPadding.y * 2.0f;

    if(ImGui::BeginTable("levels", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY, ImVec2(0.0f, height)))
    {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(around ? "Keep" : "Load", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Show", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Local Level");
        ImGui::TableSetupColumn("State");
        ImGui::TableSetupColumn("Stand-in");
        ImGui::TableHeadersRow();

        // Only the rows on screen are drawn.
        ImGuiListClipper rows;
        rows.Begin(static_cast<int>(view->levels.size()));

        while(rows.Step())
        for(int row = rows.DisplayStart; row < rows.DisplayEnd; ++row)
        {
            const auto index = static_cast<std::size_t>(row);
            const LevelStreamingView::Level& level = view->levels[index];
            ImGui::PushID(static_cast<int>(index));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            bool kept = level.kept;

            if(InspectorLayout::Checkbox("##kept", &kept))
            {
                const bool unsaved = index + 1 < m_compositeDirty.size() && m_compositeDirty[index + 1];

                if(!kept && unsaved && !around)
                {
                    m_unsavedUnload = index;
                }
                else
                {
                    request(kept ? Kind::Load : Kind::Unload, index);
                }
            }

            ImGui::TableNextColumn();
            bool shown = level.eyeVisible;

            if(InspectorLayout::Checkbox("##shown", &shown))
            {
                request(Kind::Eye, index, shown);
            }

            ImGui::SetItemTooltip("Hides the level without unloading it.");
            ImGui::TableNextColumn();

            if(ImGui::Selectable(composite.levels[index].name.c_str(), m_worldMap.selected == composite.levels[index].id))
            {
                m_worldMap.selected = composite.levels[index].id;
            }

            ImGui::TableNextColumn();
            ImGui::PushStyleColor(ImGuiCol_Text, StateColor(level));
            InspectorLayout::TextUnformatted(level.report.failures > 0 && level.state == LevelState::Unloaded ? "Failed" :
                SceneLevels::LevelStateName(level.state));
            ImGui::PopStyleColor();
            ImGui::SetItemTooltip("%s", Reasons(level).c_str());

            if(level.report.distance >= 0.0f)
            {
                ImGui::SameLine();
                InspectorLayout::TextDisabled("%.0f m", level.report.distance);
            }

            ImGui::TableNextColumn();
            InspectorLayout::TextDisabled("%s", WorldBakes::StateName(level.bake));

            if(!level.bakeDetail.empty())
            {
                ImGui::SetItemTooltip("%s", level.bakeDetail.c_str());
            }

            ImGui::PopID();
        }

        ImGui::EndTable();
    }

    ImGui::EndDisabled();

    if(m_unsavedUnload && !ImGui::IsPopupOpen("Unsaved Local Level"))
    {
        ImGui::OpenPopup("Unsaved Local Level");
    }

    if(ImGui::BeginPopupModal("Unsaved Local Level", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        const std::size_t index = m_unsavedUnload.value_or(0);
        InspectorLayout::Text("'%s' has unsaved edits.", index < composite.levels.size() ? composite.levels[index].name.c_str() : "");
        std::optional<Kind> choice;

        if(InspectorLayout::Button("Save and unload"))
        {
            choice = Kind::SaveAndUnload;
        }

        ImGui::SameLine();

        if(InspectorLayout::Button("Discard and unload"))
        {
            choice = Kind::DiscardAndUnload;
        }

        ImGui::SameLine();
        const bool cancel = InspectorLayout::Button("Cancel");

        if(choice)
        {
            request(*choice, index);
        }

        if(choice || cancel || !m_unsavedUnload)
        {
            m_unsavedUnload.reset();
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
}

void Editor::DrawWorldWindow(IDemoScene& scene)
{
    if(!m_showWorldWindow)
    {
        return;
    }

    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    const CompositeWorld* world = owner ? owner->GetCompositeWorld() : nullptr;
    const std::string title = "World - " + (world ? world->worldName : std::string("none open")) + "###LevelWorld";
    ImGui::SetNextWindowSize(ImVec2(520.0f, 760.0f), ImGuiCond_FirstUseEver);

    if(!ImGui::Begin(title.c_str(), &m_showWorldWindow))
    {
        ImGui::End();
        return;
    }

    if(!world)
    {
        ImGui::TextWrapped("Open a World to see its Local Levels and how it streams them.");
        ImGui::End();
        return;
    }

    ImGui::SeparatorText("Streaming");
    DrawLevelStreaming(*world);
    const auto selected = std::ranges::find(world->levels, m_worldMap.selected, &CompositeWorld::Level::id);

    if(selected == world->levels.end())
    {
        ImGui::SeparatorText("Level settings");
        InspectorLayout::TextDisabled("Select a Local Level above or in the Hierarchy.");
    }
    else
    {
        ImGui::PushID(selected->id.c_str());
        ImGui::SeparatorText(selected->name.c_str());
        DrawLevelStreamingSettings(*selected, static_cast<std::size_t>(selected - world->levels.begin()));

        if(InspectorLayout::TreeNode("About this level"))
        {
            constexpr float degrees = 180.0f / std::numbers::pi_v<float>;
            const ScenePlacement& placement = selected->placement;
            InspectorLayout::TextDisabled("%s", selected->relativePath.generic_string().c_str());
            InspectorLayout::Text("%zu entities, %zu lights", selected->entityCount, selected->lightCount);
            InspectorLayout::Text("Position: %.3f, %.3f, %.3f m", placement.position.x, placement.position.y, placement.position.z);
            InspectorLayout::Text("Rotation: %.2f, %.2f, %.2f deg", placement.rotation.x * degrees, placement.rotation.y * degrees,
                placement.rotation.z * degrees);

            if(selected->differencesFromWorld.empty())
            {
                InspectorLayout::TextDisabled("Environment: same as the World's.");
            }
            else
            {
                ImGui::TextWrapped("Standalone, this Local Level's own %s differ from the World's. The boxes above choose which of them this World shows.",
                    selected->differencesFromWorld.c_str());
            }

            ImGui::TreePop();
        }

        ImGui::PopID();
    }

    ImGui::SeparatorText("Documents");
    DrawCompositeDocuments(*owner, *world);
    DrawCompositeWorldInspection(*owner);
    ImGui::End();
}

void Editor::DrawSelectedLevelStreaming(const IDemoScene& scene)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    const CompositeWorld* world = owner ? owner->GetCompositeWorld() : nullptr;

    if(!world || m_orderedSelection.size() != 1)
    {
        return;
    }

    const auto selected = std::ranges::find(world->levels, m_orderedSelection.front().objectID, &CompositeWorld::Level::id);

    if(selected == world->levels.end())
    {
        return;
    }

    ImGui::PushID("LevelStreaming");
    ImGui::Separator();
    InspectorLayout::TextUnformatted("Local Level streaming");
    ImGui::SameLine();

    if(InspectorLayout::SmallButton("World window"))
    {
        m_showWorldWindow = true;
    }

    DrawLevelStreamingSettings(*selected, static_cast<std::size_t>(selected - world->levels.begin()));
    ImGui::PopID();
}

void Editor::DrawLevelStreamingSettings(const CompositeWorld::Level& level, std::size_t index)
{
    LevelStreamingSettings edited = level.streaming;
    bool changed = false;
    m_levelStreamingViewUsed = true;
    const bool byDistance = m_levelStreamingView && index < m_levelStreamingView->levels.size() ? m_levelStreamingView->levels[index].byDistance : true;

    if(!byDistance)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        InspectorLayout::TextLine("%s", m_levelStreamingView->worldByDistance ?
            "A Streaming Crossing names this level, so it loads through crossings only, not by distance." :
            "The World does not stream by distance: start levels, Streaming Crossings and scripts load it.");
        ImGui::PopStyleColor();
    }

    ImGui::BeginDisabled(IsSceneEditingLocked());
    ImGui::BeginDisabled(!byDistance);
    // Each pair keeps the second distance at least as large as the first.
    changed |= InspectorLayout::DragFloatRange2("Load / unload (m)", &edited.loadDistance, &edited.unloadDistance, 1.0f, 0.0f, FLT_MAX, "%.1f");
    changed |= InspectorLayout::DragFloatRange2("Activate / deactivate (m)", &edited.activationDistance, &edited.deactivationDistance, 1.0f, 0.0f,
        FLT_MAX, "%.1f");
    ImGui::SetItemTooltip("Within these the level simulates: physics and scripts run.");
    ImGui::EndDisabled();
    changed |= InspectorLayout::DragFloat("Distant stand-in up to (m)", &edited.proxyDistance, 10.0f, 0.0f, FLT_MAX, "%.0f");
    ImGui::SetItemTooltip("While the level is not loaded, a simple mesh baked from it is shown up to this far. 0: none.");

    if(m_levelStreamingView && index < m_levelStreamingView->levels.size())
    {
        const LevelStreamingView::Level& shown = m_levelStreamingView->levels[index];
        ImGui::BeginDisabled(m_levelStreamingView->baking);

        if(InspectorLayout::SmallButton("Bake stand-in"))
        {
            m_levelStreamingRequests.push_back({LevelStreamingRequest::Kind::BakeLevel, index, true, {}});
        }

        ImGui::EndDisabled();
        ImGui::SameLine();
        InspectorLayout::TextDisabled("%s", WorldBakes::StateName(shown.bake));

        if(!shown.bakeDetail.empty())
        {
            InspectorLayout::TextLine("%s", shown.bakeDetail.c_str());
        }
    }

    changed |= InspectorLayout::InputInt("Priority", &edited.priority);
    changed |= InspectorLayout::Checkbox("Always loaded", &edited.alwaysLoaded);
    changed |= InspectorLayout::Checkbox("Always active", &edited.alwaysActive);

    InspectorLayout::TextUnformatted("While inside its bounds, show the level's own:");
    changed |= InspectorLayout::Checkbox("Sky", &edited.ownSky);
    ImGui::SetItemTooltip("Its clouds blend in over the World's weather, which carries on unseen. Another sky type or HDRI replaces the sky.");
    changed |= InspectorLayout::Checkbox("Fog", &edited.ownFog);
    ImGui::SetItemTooltip("Haze and mist.");
    changed |= InspectorLayout::Checkbox("Exposure", &edited.ownExposure);
    ImGui::SetItemTooltip("The viewport exposure saved in the Local Level replaces the camera's.");
    ImGui::BeginDisabled(!edited.HasOwnEnvironment());
    changed |= InspectorLayout::DragFloat("Blend (s)", &edited.environmentBlendSeconds, 0.1f, 0.0f, 3600.0f, "%.1f");
    ImGui::EndDisabled();

    if(InspectorLayout::Checkbox("Own bounds", &edited.authoredBounds))
    {
        changed = true;

        if(edited.authoredBounds && edited.bounds.empty())
        {
            edited.bounds.push_back({Vector3(-10.0f, 0.0f, -10.0f), Vector3(10.0f, 10.0f, 10.0f)});
        }
    }

    ImGui::SetItemTooltip("Off: the box around the level's content, updated when the level is saved.");
    ImGui::BeginDisabled(!edited.authoredBounds);

    for(std::size_t box = 0; box < edited.bounds.size(); ++box)
    {
        ImGui::PushID(static_cast<int>(box));
        changed |= InspectorLayout::DragFloat3("Minimum", &edited.bounds[box].minimum.x, 0.1f);
        changed |= InspectorLayout::DragFloat3("Maximum", &edited.bounds[box].maximum.x, 0.1f);
        const bool remove = edited.bounds.size() > 1 && InspectorLayout::SmallButton("Remove box");
        ImGui::PopID();

        if(remove)
        {
            edited.bounds.erase(edited.bounds.begin() + static_cast<std::ptrdiff_t>(box));
            changed = true;
            break;
        }
    }

    if(edited.authoredBounds && InspectorLayout::SmallButton("Add box"))
    {
        const LevelBounds last = edited.bounds.back();
        edited.bounds.push_back(last);
        changed = true;
    }

    ImGui::EndDisabled();
    ImGui::EndDisabled();

    if(changed && !ValidateLevelStreamingSettings(edited))
    {
        m_levelStreamingRequests.push_back({LevelStreamingRequest::Kind::Settings, index, true, edited});
        m_compositeDirtyCountdown = 0;
    }
}

void Editor::DrawLoadingScreen(ImDrawList& draw, ImVec2 origin, ImVec2 size) const
{
    if(!m_levelStreamingView || !m_levelStreamingView->loadingScreen)
    {
        return;
    }

    const float height = ImGui::GetFontSize();
    const ImVec2 end(origin.x + size.x, origin.y + size.y);
    const ImVec2 bar(origin.x + size.x * 0.3f, origin.y + size.y * 0.85f);
    const float width = size.x * 0.4f;
    draw.AddRectFilled(origin, end, IM_COL32(8, 8, 10, 255));
    draw.AddText(ImVec2(bar.x, bar.y - height * 1.5f), IM_COL32(220, 220, 220, 255), "Loading");
    draw.AddRectFilled(bar, ImVec2(bar.x + width, bar.y + height * 0.4f), IM_COL32(50, 50, 55, 255));
    draw.AddRectFilled(bar, ImVec2(bar.x + width * std::clamp(*m_levelStreamingView->loadingScreen, 0.0f, 1.0f), bar.y + height * 0.4f),
        IM_COL32(220, 220, 220, 255));
}

void Editor::DrawCrossingOverlay(const FileBackedDemoScene& owner, const CompositeWorld& composite, ImDrawList& draw,
    const Matrix4& viewProjection, ImVec2 origin, ImVec2 size) const
{
    const SceneEcsShadow* shadow = owner.m_runtime ? owner.m_runtime->GetEcsShadow() : nullptr;
    const Ecs::ComponentPoolBase* pool = shadow ?
        shadow->Registry().PoolOf(Ecs::ComponentTypeIdOf<StreamingCrossingComponent>()) : nullptr;

    if(!pool)
    {
        return;
    }

    const Ecs::Registry& registry = shadow->Registry();
    const std::array<float, 2> screenOrigin{origin.x, origin.y};
    const std::array<float, 2> screenSize{size.x, size.y};

    const auto names = [&](const char* title, const std::vector<std::string>& levels)
    {
        std::string text;

        for(const std::string& id : levels)
        {
            const auto level = std::ranges::find(composite.levels, id, &CompositeWorld::Level::id);
            text += (text.empty() ? std::string("\n") + title + ": " : std::string(", ")) +
                (level != composite.levels.end() ? level->name : std::string("(missing level)"));
        }

        return text;
    };

    for(const Ecs::Entity entity : pool->Entities())
    {
        const auto* world = registry.TryGet<SceneEcs::WorldTransform>(entity);
        const auto* level = registry.TryGet<SceneEcs::LevelOwner>(entity);
        const auto* row = level ? owner.m_runtime->GetLevelTable().Find(level->levelIndex) : nullptr;
        // Editor speed P7: a slot's entity has the slot's index, so the selected test is a binary search plus one lookup.
        const auto& sortedSelection = SortedSelection();
        const bool selected = std::binary_search(sortedSelection.begin(), sortedSelection.end(), std::size_t{entity.index}) &&
            registry.EntityAt(entity.index) == entity;

        if(!world || (row && !row->Drawn()) || (!selected && !m_showLevelStreamingOverlay))
        {
            continue;
        }

        const auto& crossing = registry.Get<StreamingCrossingComponent>(entity);
        const ImU32 color = selected ? IM_COL32(255, 170, 245, 255) : IM_COL32(230, 90, 200, crossing.enabled ? 200 : 90);
        const Matrix4& model = world->current;
        std::array<Vector3, 8> corners;

        for(std::size_t corner = 0; corner < corners.size(); ++corner)
        {
            const float x = ((corner & 1) ? 0.5f : -0.5f) * crossing.size[0];
            const float y = ((corner & 2) ? 0.5f : -0.5f) * crossing.size[1];
            const float z = ((corner & 4) ? 0.5f : -0.5f) * crossing.size[2];
            corners[corner] = {model.m[0][0] * x + model.m[0][1] * y + model.m[0][2] * z + model.m[0][3],
                model.m[1][0] * x + model.m[1][1] * y + model.m[1][2] * z + model.m[1][3],
                model.m[2][0] * x + model.m[2][1] * y + model.m[2][2] * z + model.m[2][3]};
        }

        // At the first corner on screen, the top ones first: these boxes are large, and the camera is often inside one.
        std::optional<ImVec2> anchor;

        for(const std::size_t corner : {7, 6, 3, 2, 5, 4, 1, 0})
        {
            const std::array<float, 4> clip = ViewportLineClip::ToClip(viewProjection, corners[corner]);

            if(!anchor && clip[3] > ViewportLineClip::MinimumW && std::abs(clip[0]) < clip[3] && std::abs(clip[1]) < clip[3])
            {
                const auto point = ViewportLineClip::ToScreen(clip, screenOrigin, screenSize);
                anchor = ImVec2(point[0], point[1]);
            }

            for(const std::size_t axis : {1, 2, 4})
            {
                const auto edge = (corner & axis) ? std::nullopt : ViewportLineClip::Project(viewProjection, corners[corner],
                    corners[corner | axis], screenOrigin, screenSize);

                if(edge)
                {
                    draw.AddLine(ImVec2(edge->start[0], edge->start[1]), ImVec2(edge->end[0], edge->end[1]), color, selected ? 3.0f : 1.5f);
                }
            }
        }

        if(anchor)
        {
            const auto* name = registry.TryGet<SceneEcs::Name>(entity);
            const std::string label = (name ? name->value : std::string("Streaming Crossing")) + (crossing.enabled ? "" : " (off)") +
                names("Load", crossing.load) + names("Unload", crossing.unload);
            const ImVec2 text = ImGui::CalcTextSize(label.c_str());
            constexpr float margin = 3.0f;
            // Kept inside the viewport.
            const ImVec2 at((std::max)(origin.x + margin, (std::min)(anchor->x, origin.x + size.x - text.x - margin)),
                (std::max)(origin.y + margin, (std::min)(anchor->y, origin.y + size.y - text.y - margin)));
            draw.AddRectFilled(ImVec2(at.x - margin, at.y - margin), ImVec2(at.x + text.x + margin, at.y + text.y + margin),
                IM_COL32(20, 10, 20, 170));
            draw.AddText(at, color | IM_COL32(0, 0, 0, 255), label.c_str());
        }
    }
}

bool Editor::ReportStandInClick(const IDemoScene& scene, size_t slot, ImVec2 position)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    const CompositeWorld* composite = owner ? owner->GetCompositeWorld() : nullptr;
    const auto level = composite && m_standInLevel && slot != InvalidObjectSelection ? m_standInLevel(slot) : std::nullopt;

    if(!level || *level >= composite->levels.size())
    {
        return false;
    }

    constexpr double seconds = 6.0;
    m_standInNotice = StandInNotice{"\"" + composite->levels[*level].name + "\" is not loaded: this is its distant stand-in.\n"
        "Load it in the World window, or move the camera closer, to edit its objects.", position, ImGui::GetTime() + seconds};
    return true;
}

void Editor::DrawLevelStreamingOverlay(const IDemoScene& scene, ImDrawList& draw, const Matrix4& viewProjection, ImVec2 origin, ImVec2 size)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    const CompositeWorld* composite = owner ? owner->GetCompositeWorld() : nullptr;
    const LevelStreamingView* view = m_levelStreamingView;

    m_levelStreamingViewUsed = m_levelStreamingViewUsed || (m_showLevelStreamingOverlay && composite);

    if(composite)
    {
        DrawCrossingOverlay(*owner, *composite, draw, viewProjection, origin, size);
    }

    if(m_standInNotice && (!composite || ImGui::GetTime() > m_standInNotice->until))
    {
        m_standInNotice.reset();
    }

    if(m_standInNotice)
    {
        const ImVec2 text = ImGui::CalcTextSize(m_standInNotice->text.c_str());
        const float margin = 0.5f * ImGui::GetFontSize();
        const ImVec2 at((std::max)(origin.x + margin, (std::min)(m_standInNotice->position.x, origin.x + size.x - text.x - margin)),
            (std::max)(origin.y + margin, (std::min)(m_standInNotice->position.y, origin.y + size.y - text.y - margin)));
        draw.AddRectFilled(ImVec2(at.x - margin, at.y - margin), ImVec2(at.x + text.x + margin, at.y + text.y + margin),
            IM_COL32(20, 20, 20, 220), 0.5f * margin);
        draw.AddText(at, IM_COL32(255, 255, 255, 255), m_standInNotice->text.c_str());
    }

    if(!m_showLevelStreamingOverlay || !composite || !view || view->levels.size() != composite->levels.size())
    {
        return;
    }

    const auto toScreen = [&](const std::array<float, 4>& clip)
    {
        return ImVec2(origin.x + (clip[0] / clip[3] + 1.0f) * 0.5f * size.x, origin.y + (1.0f - clip[1] / clip[3]) * 0.5f * size.y);
    };
    constexpr float nearest = 0.01f;

    for(std::size_t index = 0; index < composite->levels.size(); ++index)
    {
        const CompositeWorld::Level& level = composite->levels[index];
        const ScenePlacement placement = composite->loaded[index] ?
            owner->m_runtime->GetLevelPlacement(index + 1).value_or(level.placement) : level.placement;
        const Matrix4 toClip = viewProjection * Matrix4::Translation(placement.position.ToFloat()) * Matrix4::Rotation(placement.rotation);
        const ImU32 color = StateColor(view->levels[index]);

        for(const LevelBounds& box : level.streaming.bounds)
        {
            std::array<std::array<float, 4>, 8> corners;

            for(std::size_t corner = 0; corner < corners.size(); ++corner)
            {
                const Vector3 point((corner & 1) ? box.maximum.x : box.minimum.x, (corner & 2) ? box.maximum.y : box.minimum.y,
                    (corner & 4) ? box.maximum.z : box.minimum.z);

                for(std::size_t row = 0; row < 4; ++row)
                {
                    corners[corner][row] = toClip.m[row][0] * point.x + toClip.m[row][1] * point.y + toClip.m[row][2] * point.z +
                        toClip.m[row][3];
                }
            }

            for(std::size_t corner = 0; corner < corners.size(); ++corner)
            {
                for(const std::size_t axis : {std::size_t{1}, std::size_t{2}, std::size_t{4}})
                {
                    if(corner & axis)
                    {
                        continue;
                    }

                    // The part of the edge in front of the camera: level boxes are large and often reach behind it.
                    std::array<float, 4> from = corners[corner];
                    std::array<float, 4> to = corners[corner | axis];

                    if(from[3] < nearest && to[3] < nearest)
                    {
                        continue;
                    }

                    std::array<float, 4>& behind = from[3] < to[3] ? from : to;
                    const std::array<float, 4>& front = from[3] < to[3] ? to : from;

                    if(behind[3] < nearest)
                    {
                        const float cut = (nearest - behind[3]) / (front[3] - behind[3]);

                        for(std::size_t row = 0; row < 4; ++row)
                        {
                            behind[row] += cut * (front[row] - behind[row]);
                        }
                    }

                    draw.AddLine(toScreen(from), toScreen(to), color, 1.5f);
                }
            }

            if(corners[7][3] > nearest)
            {
                const std::string label = level.name + " (" + SceneLevels::LevelStateName(view->levels[index].state) + ")";
                draw.AddText(toScreen(corners[7]), color, label.c_str());
            }
        }
    }
}
