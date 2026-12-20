// The World map: an open World's Local Levels seen from above, what is likely to go wrong when it streams, and the tools that change
// which level an object belongs to (Split into grid, Move to level).
#include "Editor/Editor.h"

#include "Core/Log.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Math/Matrix4.h"
#include "Project/ProjectPaths.h"

#include <imgui.h>
#include <ImGuizmo.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <format>
#include <tuple>
#include <utility>

namespace
{
using LevelStreaming::LevelState;

constexpr float SmallestMetresPerPixel = 0.005f;
constexpr float LargestMetresPerPixel = 1000.0f;

ImU32 FillColor(LevelState state, bool failed)
{
    if(failed)
    {
        return IM_COL32(240, 90, 80, 90);
    }

    switch(state)
    {
    case LevelState::Unloaded:
        return IM_COL32(150, 150, 150, 45);
    case LevelState::Revealed:
        return IM_COL32(90, 160, 255, 80);
    case LevelState::Active:
        return IM_COL32(110, 220, 110, 80);
    default:
        return IM_COL32(245, 205, 80, 80);
    }
}

// X and Z of a point in the World.
struct Ground
{
    double x = 0.0;
    double z = 0.0;
};

Ground ToGround(const ScenePlacement& placement, const Matrix4& rotation, const Vector3& point)
{
    return {placement.position.x + rotation.m[0][0] * point.x + rotation.m[0][1] * point.y + rotation.m[0][2] * point.z,
        placement.position.z + rotation.m[2][0] * point.x + rotation.m[2][1] * point.y + rotation.m[2][2] * point.z};
}

// A box's footprint corners, in order around it. Exact for levels turned about Y; a tilted level shows its base.
std::array<Ground, 4> Footprint(const ScenePlacement& placement, const LevelBounds& box)
{
    const Matrix4 rotation = Matrix4::Rotation(placement.rotation);
    const float y = box.minimum.y;
    return {ToGround(placement, rotation, {box.minimum.x, y, box.minimum.z}), ToGround(placement, rotation, {box.maximum.x, y, box.minimum.z}),
        ToGround(placement, rotation, {box.maximum.x, y, box.maximum.z}), ToGround(placement, rotation, {box.minimum.x, y, box.maximum.z})};
}

bool Inside(const std::array<Ground, 4>& corners, const Ground& point)
{
    bool positive = false;
    bool negative = false;

    for(std::size_t index = 0; index < corners.size(); ++index)
    {
        const Ground& from = corners[index];
        const Ground& to = corners[(index + 1) % corners.size()];
        const double side = (to.x - from.x) * (point.z - from.z) - (to.z - from.z) * (point.x - from.x);
        positive = positive || side > 0.0;
        negative = negative || side < 0.0;
    }

    return !(positive && negative);
}

double Area(const LevelBounds& box)
{
    return static_cast<double>(box.maximum.x - box.minimum.x) * (box.maximum.z - box.minimum.z);
}

std::optional<std::size_t> LevelIndex(const CompositeWorld& world, const std::string& id)
{
    for(std::size_t index = 0; index < world.levels.size(); ++index)
    {
        if(world.levels[index].id == id)
        {
            return index;
        }
    }

    return std::nullopt;
}

ScenePlacement PlacementOf(const FileSceneRuntime& runtime, const CompositeWorld& world, std::size_t index)
{
    const CompositeWorld::Level& level = world.levels[index];
    return world.loaded[index] ? runtime.GetLevelPlacement(index + 1).value_or(level.placement) : level.placement;
}
}

std::optional<Editor::LevelSelection> Editor::SelectedLevelObjects(const FileBackedDemoScene& owner) const
{
    const CompositeWorld* world = owner.GetCompositeWorld();

    if(!world || !owner.m_runtime || m_orderedSelection.empty())
    {
        return std::nullopt;
    }

    LevelSelection selection;

    for(const auto& object : m_orderedSelection)
    {
        const std::optional<CompositeWorld::Entity> entity = world->Find(object.objectID);

        if(!entity || entity->kind == CompositeWorld::EntityKind::LevelRoot ||
            (!selection.levelID.empty() && selection.levelID != entity->levelID))
        {
            return std::nullopt;
        }

        selection.levelID = entity->levelID;
        selection.entities.push_back(entity->originalID);
    }

    return selection;
}

void Editor::DrawMoveToLevelMenu(const FileBackedDemoScene& owner)
{
    const CompositeWorld* world = owner.GetCompositeWorld();

    if(!world || !ImGui::BeginMenu("Move to Level"))
    {
        return;
    }

    const std::optional<LevelSelection> selection = SelectedLevelObjects(owner);

    if(!selection)
    {
        ImGui::TextDisabled("Select objects of one level.");
        ImGui::EndMenu();
        return;
    }

    const auto item = [&](const std::string& id, const std::string& name)
    {
        if(ImGui::MenuItem(name.c_str(), nullptr, false, id != selection->levelID))
        {
            m_levelEditRequest = LevelEditRequest{LevelEditRequest::Kind::Move, selection->levelID, id, selection->entities};
        }
    };
    item(world->worldID, "World '" + world->worldName + "'");
    ImGui::Separator();
    const auto shown = static_cast<float>((std::min)(world->levels.size(), std::size_t{24}));

    if(ImGui::BeginChild("levels", ImVec2(ImGui::GetFontSize() * 18.0f, ImGui::GetTextLineHeightWithSpacing() * shown)))
    {
        for(std::size_t index = 0; index < world->levels.size(); ++index)
        {
            ImGui::PushID(static_cast<int>(index));
            item(world->levels[index].id, world->levels[index].name);
            ImGui::PopID();
        }
    }

    ImGui::EndChild();
    ImGui::EndMenu();
}

void Editor::ProcessLevelEditing(const ProjectPaths& paths, ProjectAssetRegistry& registry, const FileBackedDemoScene* activeScene)
{
    const std::optional<LevelEditRequest> request = std::exchange(m_levelEditRequest, std::nullopt);
    const CompositeWorld* world = activeScene ? activeScene->GetCompositeWorld() : nullptr;

    if(!request || !world || !activeScene->m_runtime)
    {
        return;
    }

    using Kind = LevelEditRequest::Kind;
    std::string error;
    bool dirty = false;
    m_levelEditNotes.clear();

    if(IsSceneEditingLocked() || m_inspectorPanel.HasUnsavedChanges() || m_materialLeaveAction != MaterialLeaveAction::None ||
        m_sceneOperationPending)
    {
        error = "Finish the edit or scene operation in progress first.";
    }
    else if(!activeScene->CheckUnsavedChanges(dirty, &error) || dirty)
    {
        error = error.empty() ? "Save the World first (Save All): this changes the levels' files." : error;
    }
    else if(request->kind == Kind::Undo)
    {
        if(ProjectLevelEditing::Revert(paths, registry, m_levelEditUndo, error))
        {
            m_levelEditStatus = "Undone: " + m_levelEditUndo.description + ".";
            m_levelEditUndo = {};
        }
    }
    else
    {
        const std::optional<AssetID> worldID = AssetID::Parse(world->worldID);
        const std::optional<AssetID> source = AssetID::Parse(request->source);
        const std::optional<AssetID> target = AssetID::Parse(request->target);
        const std::optional<std::size_t> sourceLevel = LevelIndex(*world, request->source);
        const ProjectLevelEditing::EntityBounds bounds = activeScene->m_runtime->ComputeEntityBounds(sourceLevel ? *sourceLevel + 1 : 0);
        ProjectLevelEditing::Result result;
        bool done = false;

        if(!worldID || !source || (request->kind == Kind::Move && !target))
        {
            error = "The level is not part of the project.";
        }
        else if(request->kind == Kind::Split)
        {
            done = ProjectLevelEditing::SplitIntoGrid(paths, registry, *worldID, *source, request->cellSize, bounds, result, error);
        }
        else
        {
            done = ProjectLevelEditing::MoveEntities(paths, registry, *worldID, *source, request->entities, *target, bounds, result, error);
        }

        if(done)
        {
            m_levelEditStatus = result.undo.description + ".";
            m_levelEditNotes = std::move(result.notes);
            m_levelEditUndo = std::move(result.undo);
            m_levelEditUndoWorld = world->worldID;
        }
    }

    m_levelEditFailed = !error.empty();

    if(m_levelEditFailed)
    {
        m_levelEditStatus = error;
        Log::Error("World map: " + error);
        ReportLifecycleMessage(error);
        return;
    }

    Log::Info("World map: " + m_levelEditStatus);

    for(const std::string& note : m_levelEditNotes)
    {
        Log::Warning("World map: " + note);
    }

    // The files changed; the World is opened again from them.
    QueueFileRequest(FileRequest{FileRequestType::Load, paths.GetRoot() / world->worldRelativePath});
    m_worldMap.warningsStale = true;
    m_assetBrowser.InvalidateFileListings();
    m_sceneMembership.Invalidate();
}

bool Editor::QueueLevelEditUndo(const IDemoScene& scene)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    const CompositeWorld* world = owner ? owner->GetCompositeWorld() : nullptr;

    if(!world || !m_levelEditUndo || m_levelEditUndoWorld != world->worldID)
    {
        return false;
    }

    m_levelEditRequest = LevelEditRequest{LevelEditRequest::Kind::Undo, {}, {}, {}};
    return true;
}

void Editor::DrawWorldMap(IDemoScene& scene)
{
    if(!m_worldMap.open)
    {
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(960.0f, 600.0f), ImGuiCond_FirstUseEver);

    if(!ImGui::Begin("World Map", &m_worldMap.open))
    {
        ImGui::End();
        return;
    }

    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    const CompositeWorld* world = owner ? owner->GetCompositeWorld() : nullptr;
    m_levelStreamingViewUsed = m_levelStreamingViewUsed || world;

    if(!world || !owner->m_runtime || !m_levelStreamingView || m_levelStreamingView->levels.size() != world->levels.size())
    {
        ImGui::TextDisabled("Open a World to see its Local Levels.");
        ImGui::End();
        return;
    }

    const std::optional<std::size_t> selected = LevelIndex(*world, m_worldMap.selected);
    const float side = ImGui::GetFontSize() * 22.0f;

    if(ImGui::BeginChild("map", ImVec2((std::max)(ImGui::GetContentRegionAvail().x - side, 100.0f), 0.0f), ImGuiChildFlags_Borders,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
    {
        DrawWorldMapCanvas(*owner, *world, selected);
    }

    ImGui::EndChild();
    ImGui::SameLine();

    if(ImGui::BeginChild("side"))
    {
        DrawWorldMapSide(*owner, *world, selected);
    }

    ImGui::EndChild();
    ImGui::End();
}

void Editor::DrawWorldMapCanvas(FileBackedDemoScene& owner, const CompositeWorld& world, std::optional<std::size_t> selected)
{
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 size = ImGui::GetContentRegionAvail();

    if(size.x < 8.0f || size.y < 8.0f)
    {
        return;
    }

    ImGui::InvisibleButton("canvas", size,
        ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle | ImGuiButtonFlags_MouseButtonRight);
    const bool hovered = ImGui::IsItemHovered();
    const ImGuiIO& io = ImGui::GetIO();
    WorldMapState& map = m_worldMap;

    if(map.fit || map.worldID != world.worldID)
    {
        Ground low{DBL_MAX, DBL_MAX};
        Ground high{-DBL_MAX, -DBL_MAX};

        for(std::size_t index = 0; index < world.levels.size(); ++index)
        {
            for(const LevelBounds& box : world.levels[index].streaming.bounds)
            {
                for(const Ground& corner : Footprint(PlacementOf(*owner.m_runtime, world, index), box))
                {
                    low = {(std::min)(low.x, corner.x), (std::min)(low.z, corner.z)};
                    high = {(std::max)(high.x, corner.x), (std::max)(high.z, corner.z)};
                }
            }
        }

        if(high.x >= low.x)
        {
            map.centreX = (low.x + high.x) * 0.5;
            map.centreZ = (low.z + high.z) * 0.5;
            map.metresPerPixel = static_cast<float>((std::max)((high.x - low.x) / size.x, (high.z - low.z) / size.y) * 1.1);
        }

        map.metresPerPixel = std::clamp(map.metresPerPixel, SmallestMetresPerPixel, LargestMetresPerPixel);
        map.fit = false;
        map.warningsStale = map.warningsStale || map.worldID != world.worldID;
        map.worldID = world.worldID;
    }

    const ImVec2 middle(origin.x + size.x * 0.5f, origin.y + size.y * 0.5f);
    const auto toWorld = [&](const ImVec2& point)
    {
        return Ground{map.centreX + (point.x - middle.x) * map.metresPerPixel, map.centreZ - (point.y - middle.y) * map.metresPerPixel};
    };

    if(ImGui::IsItemActive() && (ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 0.0f) || ImGui::IsMouseDragging(ImGuiMouseButton_Right, 0.0f)))
    {
        map.centreX -= io.MouseDelta.x * map.metresPerPixel;
        map.centreZ += io.MouseDelta.y * map.metresPerPixel;
    }

    if(hovered && io.MouseWheel != 0.0f)
    {
        // The point under the cursor stays there.
        const Ground before = toWorld(io.MousePos);
        map.metresPerPixel = std::clamp(map.metresPerPixel * std::pow(0.85f, io.MouseWheel), SmallestMetresPerPixel, LargestMetresPerPixel);
        const Ground after = toWorld(io.MousePos);
        map.centreX += before.x - after.x;
        map.centreZ += before.z - after.z;
    }

    const auto toScreen = [&](const Ground& point)
    {
        return ImVec2(middle.x + static_cast<float>((point.x - map.centreX) / map.metresPerPixel),
            middle.y - static_cast<float>((point.z - map.centreZ) / map.metresPerPixel));
    };
    ImDrawList& draw = *ImGui::GetWindowDrawList();
    const ImVec2 end(origin.x + size.x, origin.y + size.y);
    draw.PushClipRect(origin, end, true);

    // A grid of 1, 10, 100, ... m whose lines are at least 24 pixels apart.
    const double step = std::pow(10.0, std::ceil(std::log10(24.0 * map.metresPerPixel)));
    const Ground low = toWorld(ImVec2(origin.x, end.y));
    const Ground high = toWorld(ImVec2(end.x, origin.y));
    const auto lineColor = [step](double at)
    {
        return std::abs(at) < step * 0.5 ? IM_COL32(255, 255, 255, 70) : IM_COL32(255, 255, 255, 20);
    };

    for(double x = std::ceil(low.x / step) * step; x <= high.x; x += step)
    {
        const float screen = toScreen({x, 0.0}).x;
        draw.AddLine(ImVec2(screen, origin.y), ImVec2(screen, end.y), lineColor(x));
    }

    for(double z = std::ceil(low.z / step) * step; z <= high.z; z += step)
    {
        const float screen = toScreen({0.0, z}).y;
        draw.AddLine(ImVec2(origin.x, screen), ImVec2(end.x, screen), lineColor(z));
    }

    const Ground cursor = toWorld(io.MousePos);
    std::optional<std::size_t> under;
    double underArea = 0.0;

    for(std::size_t index = 0; index < world.levels.size(); ++index)
    {
        const CompositeWorld::Level& level = world.levels[index];
        const LevelStreamingView::Level& state = m_levelStreamingView->levels[index];
        const ScenePlacement placement = PlacementOf(*owner.m_runtime, world, index);
        const bool isSelected = selected == index;

        for(const LevelBounds& box : level.streaming.bounds)
        {
            const std::array<Ground, 4> corners = Footprint(placement, box);
            std::array<ImVec2, 4> points;
            ImVec2 minimum(FLT_MAX, FLT_MAX);
            ImVec2 maximum(-FLT_MAX, -FLT_MAX);

            for(std::size_t corner = 0; corner < corners.size(); ++corner)
            {
                points[corner] = toScreen(corners[corner]);
                minimum = ImVec2((std::min)(minimum.x, points[corner].x), (std::min)(minimum.y, points[corner].y));
                maximum = ImVec2((std::max)(maximum.x, points[corner].x), (std::max)(maximum.y, points[corner].y));
            }

            if(maximum.x < origin.x || minimum.x > end.x || maximum.y < origin.y || minimum.y > end.y)
            {
                continue;
            }

            const ImU32 fill = FillColor(state.state, state.report.failures > 0 && state.state == LevelState::Unloaded);
            draw.AddConvexPolyFilled(points.data(), static_cast<int>(points.size()), fill);
            draw.AddPolyline(points.data(), static_cast<int>(points.size()),
                isSelected ? IM_COL32(255, 255, 255, 255) : (fill | IM_COL32(0, 0, 0, 200)), ImDrawFlags_Closed, isSelected ? 2.5f : 1.0f);

            if(maximum.x - minimum.x > ImGui::GetFontSize() * 3.0f && maximum.y - minimum.y > ImGui::GetFontSize())
            {
                draw.PushClipRect(minimum, maximum, true);
                draw.AddText(ImVec2(minimum.x + 4.0f, minimum.y + 2.0f), IM_COL32(230, 230, 230, 220), level.name.c_str());
                draw.PopClipRect();
            }

            // The smallest level under the cursor: an interior lies inside its surroundings.
            if(hovered && Inside(corners, cursor) && (!under || Area(box) < underArea))
            {
                under = index;
                underArea = Area(box);
            }
        }
    }

    // The cells a split would make.
    if(selected && map.previewLevel == world.levels[*selected].id)
    {
        const ScenePlacement placement = PlacementOf(*owner.m_runtime, world, *selected);
        const float cellSize = std::get<1>(map.previewOf);

        for(const auto& [cell, count] : map.preview)
        {
            const float x = static_cast<float>(cell.x) * cellSize;
            const float z = static_cast<float>(cell.z) * cellSize;
            const std::array<Ground, 4> corners = Footprint(placement, {Vector3(x, 0.0f, z), Vector3(x + cellSize, 0.0f, z + cellSize)});
            std::array<ImVec2, 4> points;
            std::ranges::transform(corners, points.begin(), toScreen);
            draw.AddPolyline(points.data(), static_cast<int>(points.size()), IM_COL32(255, 170, 60, 200), ImDrawFlags_Closed, 1.0f);
        }
    }

    // The camera and where it looks.
    const Camera& camera = owner.GetViewSettings().GetCamera();
    const Vector3 position = camera.GetPosition();
    const Vector3 ahead = camera.GetTarget() - position;
    const float length = std::hypot(ahead.x, ahead.z);
    const ImVec2 eye = toScreen({position.x, position.z});
    draw.AddCircleFilled(eye, 5.0f, IM_COL32(255, 255, 255, 255));

    if(length > 1.0e-4f)
    {
        draw.AddLine(eye, ImVec2(eye.x + ahead.x / length * 18.0f, eye.y - ahead.z / length * 18.0f), IM_COL32(255, 255, 255, 255), 2.0f);
    }

    const std::string scale = std::format("{:g} m", step);
    draw.AddText(ImVec2(origin.x + 8.0f, end.y - ImGui::GetFontSize() - 6.0f), IM_COL32(200, 200, 200, 255), scale.c_str());
    draw.PopClipRect();

    if(under)
    {
        ImGui::SetTooltip("%s\n%s, %zu objects\nDouble-click to fly there", world.levels[*under].name.c_str(),
            SceneLevels::LevelStateName(m_levelStreamingView->levels[*under].state), world.levels[*under].entityCount);
    }

    if(hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    {
        map.selected = under ? world.levels[*under].id : std::string();
    }

    if(under && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !IsSceneEditingLocked())
    {
        const LevelBounds& box = world.levels[*under].streaming.bounds.front();
        const ScenePlacement placement = PlacementOf(*owner.m_runtime, world, *under);
        const Ground centre = ToGround(placement, Matrix4::Rotation(placement.rotation), (box.minimum + box.maximum) * 0.5f);
        const float reach = (std::max)(0.5f * std::hypot(box.maximum.x - box.minimum.x, box.maximum.z - box.minimum.z), 5.0f);
        const Vector3 target(static_cast<float>(centre.x), static_cast<float>(placement.position.y) + box.minimum.y, static_cast<float>(centre.z));
        Camera& moved = owner.GetViewSettings().GetCamera();
        moved.SetPosition(target + Vector3(0.0f, reach * 0.8f, -reach));
        moved.SetTarget(target);
    }
}

void Editor::DrawWorldMapSide(FileBackedDemoScene& owner, const CompositeWorld& world, std::optional<std::size_t> selected)
{
    WorldMapState& map = m_worldMap;

    if(ImGui::Button("Show all"))
    {
        map.fit = true;
    }

    ImGui::SameLine();
    ImGui::TextDisabled("Wheel zooms, right drag moves");
    ImGui::BeginDisabled(IsSceneEditingLocked() || m_sceneOperationPending);

    if(m_levelEditUndo && m_levelEditUndoWorld == world.worldID)
    {
        if(ImGui::Button("Undo"))
        {
            QueueLevelEditUndo(owner);
        }

        ImGui::SameLine();
        ImGui::TextWrapped("%s", m_levelEditUndo.description.c_str());
    }

    if(!m_levelEditStatus.empty())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, m_levelEditFailed ? ImVec4(1.0f, 0.45f, 0.35f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_Text));
        ImGui::TextWrapped("%s", m_levelEditStatus.c_str());
        ImGui::PopStyleColor();

        for(const std::string& note : m_levelEditNotes)
        {
            ImGui::TextWrapped("- %s", note.c_str());
        }
    }

    ImGui::SeparatorText(selected ? world.levels[*selected].name.c_str() : "No level selected");
    map.previewLevel.clear();

    if(selected)
    {
        DrawWorldMapLevel(owner, world, *selected);
    }

    ImGui::EndDisabled();

    // Gathering them walks every loaded object, so it runs when the map opens, after a change here, and on request.
    if(map.warningsStale)
    {
        map.warnings = FindLevelWarnings(world, owner.m_runtime->CaptureLevelContents());
        map.warningsStale = false;
    }

    ImGui::SeparatorText(std::format("Warnings ({})", map.warnings.size()).c_str());

    if(ImGui::SmallButton("Check again"))
    {
        map.warningsStale = true;
    }

    if(std::ranges::find(world.loaded, false) != world.loaded.end())
    {
        ImGui::SameLine();
        ImGui::TextDisabled("Only loaded levels are looked into.");
    }

    for(std::size_t warning = 0; warning < map.warnings.size(); ++warning)
    {
        const LevelWarning& entry = map.warnings[warning];
        const bool ofLevel = entry.level && *entry.level < world.levels.size();
        ImGui::PushID(static_cast<int>(warning));
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s", ofLevel ? world.levels[*entry.level].name.c_str() : world.worldName.c_str());

        if(ofLevel && ImGui::IsItemClicked())
        {
            map.selected = world.levels[*entry.level].id;
        }

        ImGui::TextWrapped("%s", entry.text.c_str());
        ImGui::PopID();
    }
}

void Editor::DrawWorldMapLevel(FileBackedDemoScene& owner, const CompositeWorld& world, std::size_t index)
{
    using Kind = LevelStreamingRequest::Kind;
    WorldMapState& map = m_worldMap;
    const CompositeWorld::Level& level = world.levels[index];
    const LevelStreamingView::Level& state = m_levelStreamingView->levels[index];
    ImGui::Text("%s, %zu objects, %zu lights", SceneLevels::LevelStateName(state.state), level.entityCount, level.lightCount);
    bool kept = state.kept;

    if(ImGui::Checkbox("Keep loaded", &kept))
    {
        m_levelStreamingRequests.push_back({kept ? Kind::Load : Kind::Unload, index, true, {}});
    }

    if(const std::optional<LevelSelection> objects = SelectedLevelObjects(owner); objects && objects->levelID != level.id)
    {
        if(ImGui::Button(std::format("Move {} selected here", objects->entities.size()).c_str()))
        {
            m_levelEditRequest = LevelEditRequest{LevelEditRequest::Kind::Move, objects->levelID, level.id, objects->entities};
        }

        ImGui::SetItemTooltip("The objects and everything below them stay where they are in the World.\n"
            "Saves the levels' files and opens the World again.");
    }

    ImGui::BeginDisabled(!world.loaded[index]);

    if(ImGui::Button("Recompute bounds"))
    {
        if(const std::optional<LevelBounds> bounds = owner.m_runtime->ComputeLevelBounds(index + 1))
        {
            LevelStreamingSettings settings = level.streaming;
            settings.authoredBounds = false;
            settings.bounds = {*bounds};
            m_levelStreamingRequests.push_back({Kind::Settings, index, true, settings});
            m_compositeDirtyCountdown = 0;
        }
        else
        {
            m_levelEditFailed = true;
            m_levelEditStatus = "Some meshes of the level are still loading; try again in a moment.";
        }
    }

    ImGui::EndDisabled();
    ImGui::SetItemTooltip(world.loaded[index] ? "The box around everything in the level, in place of bounds set by hand." :
        "Load the level first.");
    ImGui::Checkbox("Edit bounds in the viewport", &map.editBounds);
    ImGui::SetItemTooltip("Drag the box's handles. The bounds are then your own and no longer follow the content.");

    if(!ImGui::TreeNode("Split into grid"))
    {
        return;
    }

    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
    ImGui::InputFloat("Cell size (m)", &map.cellSize, 8.0f, 32.0f, "%.0f");
    map.cellSize = std::clamp(map.cellSize, ProjectLevelEditing::MinimumCellSize, 100'000.0f);

    if(!world.loaded[index] || world.localSources[index].released)
    {
        ImGui::TextDisabled("Load the level first.");
        ImGui::TreePop();
        return;
    }

    const std::string& bytes = world.localSources[index].bytes;
    const std::tuple<std::string, float, const void*, std::size_t> previewOf{level.id, map.cellSize, bytes.data(), bytes.size()};

    if(map.previewOf != previewOf)
    {
        map.previewOf = previewOf;
        map.preview = ProjectLevelEditing::PreviewGrid(world.localSources[index].document, map.cellSize);
    }

    map.previewLevel = level.id;
    std::size_t fewest = level.entityCount;
    std::size_t most = 0;

    for(const auto& [cell, count] : map.preview)
    {
        fewest = (std::min)(fewest, count);
        most = (std::max)(most, count);
    }

    ImGui::Text("%zu levels of %zu to %zu objects", map.preview.size(), fewest, most);
    ImGui::BeginDisabled(map.preview.size() < 2 || map.preview.size() > ProjectLevelEditing::MaximumCells);

    if(ImGui::Button("Split"))
    {
        m_levelEditRequest = LevelEditRequest{LevelEditRequest::Kind::Split, level.id, {}, {}, map.cellSize};
    }

    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Each object goes, with everything below it, to the cell its pivot is in.\n"
        "The original level stays in the project without a World.");
    ImGui::TreePop();
}

bool Editor::DrawLevelBoundsGizmo(IDemoScene& scene)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    const CompositeWorld* world = owner ? owner->GetCompositeWorld() : nullptr;
    const std::optional<std::size_t> selected = world && m_worldMap.open && m_worldMap.editBounds && !IsSceneEditingLocked() && owner->m_runtime ?
        LevelIndex(*world, m_worldMap.selected) : std::nullopt;

    if(!selected || world->levels[*selected].streaming.bounds.empty() || m_viewportImage.size.x <= 0.0f || m_viewportImage.size.y <= 0.0f)
    {
        return false;
    }

    const CompositeWorld::Level& level = world->levels[*selected];
    const ScenePlacement placement = PlacementOf(*owner->m_runtime, *world, *selected);
    const Matrix4 toWorld = Matrix4::Translation(placement.position.ToFloat()) * Matrix4::Rotation(placement.rotation);
    const LevelBounds& box = level.streaming.bounds.front();
    const Vector3 size((std::max)(box.maximum.x - box.minimum.x, 0.01f), (std::max)(box.maximum.y - box.minimum.y, 0.01f),
        (std::max)(box.maximum.z - box.minimum.z, 0.01f));
    const Camera& camera = owner->GetViewSettings().GetCamera();
    const Matrix4 view = camera.GetViewMatrix().Transpose();
    const Matrix4 projection = camera.GetProjectionMatrix().Transpose();
    Matrix4 model = (toWorld * Matrix4::Translation((box.minimum + box.maximum) * 0.5f) * Matrix4::Scale(size)).Transpose();
    constexpr float Unit[6]{-0.5f, -0.5f, -0.5f, 0.5f, 0.5f, 0.5f};

    ImGui::Begin("Scene Viewport", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGuizmo::SetOrthographic(false);
    ImGuizmo::SetDrawlist();
    ImGui::GetWindowDrawList()->PushClipRect(m_viewportImage.position,
        ImVec2(m_viewportImage.position.x + m_viewportImage.size.x, m_viewportImage.position.y + m_viewportImage.size.y), true);
    ImGuizmo::SetRect(m_viewportImage.position.x, m_viewportImage.position.y, m_viewportImage.size.x, m_viewportImage.size.y);
    ImGuizmo::Enable(!m_cameraLooking && !m_sceneOperationPending && (m_viewportHovered || ImGuizmo::IsUsing()) &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId));
    const bool changed = ImGuizmo::Manipulate(&view.m[0][0], &projection.m[0][0], ImGuizmo::TRANSLATE, ImGuizmo::LOCAL, &model.m[0][0],
        nullptr, nullptr, Unit);
    ImGui::GetWindowDrawList()->PopClipRect();
    ImGui::End();

    if(changed)
    {
        const Matrix4 local = toWorld.Inverse() * model.Transpose();
        const Vector3 centre(local.m[0][3], local.m[1][3], local.m[2][3]);
        const auto half = [&local](std::size_t column)
        {
            return 0.5f * std::hypot(local.m[0][column], local.m[1][column], local.m[2][column]);
        };
        const Vector3 reach(half(0), half(1), half(2));
        LevelStreamingSettings settings = level.streaming;
        settings.authoredBounds = true;
        settings.bounds.front() = {centre - reach, centre + reach};

        if(!ValidateLevelStreamingSettings(settings))
        {
            m_levelStreamingRequests.push_back({LevelStreamingRequest::Kind::Settings, *selected, true, settings});
            m_compositeDirtyCountdown = 0;
        }
    }

    return true;
}
