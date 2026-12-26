// Decal phase P4: the accumulation paint brush (Tools > Accumulation Paint). Design: build/decals/Decal_System_Design.md §8.
// Paint tool additions (2026-12-21): the brush is the Editor brush component (Editor/Brush): its panel draws the presets, the
// brush's sections and the stroke preview, and this tool adds its own sections (Channels, Erase, Object Lock) and turns the
// brush's samples into accumulation splats (AccumulationBrushShapes).
// Brush tips and eraser (2026-12-21): any decal material's color or mask texture as a tip; the Paint / Erase tool (X switches,
// Shift erases one stroke), with its own Erase strength and what it erases in the Erase section.
// Paint canvases (2026-12-23): fine strokes (Storage: Auto below 25 cm, or Canvas) paint canvas tiles (PaintCanvas.h) instead of
// the volume, down to 2 mm; snow and ice still go to the volume. An erasing stroke clears canvases always, and the volume too
// when it is a volume stroke.

#include "Editor/Editor.h"
#include "Editor/InspectorLayout.h"
#include "Editor/SliderInput.h"

#include "DemoContent/FileBackedDemoScene.h"
#include "Editor/AccumulationBrushShapes.h"
#include "Editor/Brush/BrushPanel.h"
#include "Editor/ViewportLineClip.h"
#include "Renderer/Decals/DecalGpuTypes.h"
#include "Renderer/ImageLoader.h"
#include "Scene/FileSceneRuntime.h"
#include "assets/DecalMaterialAsset.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectAssetResolver.h"
#include "imgui.h"
#include "ImGuizmo.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <numbers>
#include <string>
#include <vector>

namespace
{
    constexpr const char* ChannelNames[Accumulation::ChannelCount] = {"Grime", "Soot", "Dust", "Wetness", "Snow", "Ice"};
    // Each channel's color in the panel's preview (as its deposit tints a surface).
    constexpr ImU32 ChannelInks[Accumulation::ChannelCount] = {IM_COL32(107, 94, 77, 255), IM_COL32(16, 14, 13, 255),
        IM_COL32(158, 143, 120, 255), IM_COL32(56, 92, 158, 255), IM_COL32(237, 240, 245, 255), IM_COL32(158, 219, 242, 255)};
    // Strokes kept for undo; the oldest go first.
    constexpr std::size_t StrokeHistoryLimit = 32;

    // The preview's ink: the channel with the largest share (red while erasing).
    ImU32 PreviewInk(const AccumulationBrushShapes::Target& target)
    {
        if(target.erase)
        {
            return IM_COL32(200, 70, 70, 255);
        }

        const auto largest = std::max_element(target.channelAmounts.begin(), target.channelAmounts.end());
        return ChannelInks[static_cast<std::size_t>(std::distance(target.channelAmounts.begin(), largest))];
    }

    // A texture tip's cache key: the texture, the channel it reads and whether it is inverted.
    std::string TipCacheKey(const Brush::Settings& settings)
    {
        return settings.tipTexture + "|" + std::to_string(static_cast<int>(settings.tipChannel)) + (settings.tipInvert ? "|inverted" :
            "");
    }

    // The textures of the project's decal materials (color and mask), labelled by material.
    std::vector<std::pair<std::string, std::string>> ListTipTextures(const ProjectPaths& projectPaths,
        const ProjectAssetRegistry& registry)
    {
        std::vector<std::pair<std::string, std::string>> textures;

        for(const AssetRecord& record : registry.GetAssets(AssetType::DecalMaterial))
        {
            const AssetResolution resolved = ProjectAssetResolver::Resolve(projectPaths, registry, record.id);
            DecalMaterialData material;

            if(resolved.status != AssetAvailability::Available || !DecalMaterials::LoadFromFile(resolved.resolvedPath, material))
            {
                continue;
            }

            const std::string name = record.relativePath.stem().string();
            const auto add = [&textures](const std::string& label, const std::optional<std::string>& reference)
            {
                const bool listed = reference && std::any_of(textures.begin(), textures.end(),
                    [&reference](const auto& entry) { return entry.second == *reference; });

                if(reference && !listed)
                {
                    textures.emplace_back(label, *reference);
                }
            };
            add(name + " (color)", material.colorTexture);
            add(name + " (mask)", material.maskTexture);
        }

        std::sort(textures.begin(), textures.end());
        return textures;
    }

    // A texture tip from its source image; null when it cannot load.
    std::shared_ptr<const Brush::TipImage> LoadTipTexture(const Brush::Settings& settings, const ProjectPaths& projectPaths,
        const ProjectAssetRegistry& registry)
    {
        const auto id = AssetID::ParseReference(settings.tipTexture);
        const AssetResolution resolved = id ? ProjectAssetResolver::Resolve(projectPaths, registry, *id) : AssetResolution{};
        ImageData image;

        if(resolved.status != AssetAvailability::Available || !ImageLoader::Load(resolved.resolvedPath, image))
        {
            return nullptr;
        }

        return Brush::TipFromPixels(image.pixels.data(), static_cast<int>(image.width), static_cast<int>(image.height),
            static_cast<int>(image.channels), settings.tipChannel, settings.tipInvert);
    }

    void DrawChannelsSection(AccumulationBrushShapes::Target& target)
    {
        InspectorLayout::TextDisabled("Each channel's share of a dab (Flow sets the dab).");

        for(std::size_t channel = 0; channel < Accumulation::ChannelCount; ++channel)
        {
            ImGui::PushID(static_cast<int>(channel));
            bool used = target.channelAmounts[channel] > 0.0f;

            // Inspector rows: the channel name in the label column, the box and the amount slider in the value column.
            bool clicked = false;
            bool laid = false;

            {
                InspectorLayout::Row row(ChannelNames[channel], InspectorLayout::ValueShape::Square);
                laid = row.Laid();
                clicked = ImGui::Checkbox(ChannelNames[channel], &used);
            }

            if(clicked)
            {
                target.channelAmounts[channel] = used ? 1.0f : 0.0f;
            }

            if(laid)
            {
                ImGui::SameLine();
            }
            else
            {
                ImGui::SameLine(110.0f);
            }
            ImGui::SetNextItemWidth(-FLT_MIN);
            float percent = target.channelAmounts[channel] * 100.0f;

            if(SliderInput::SliderFloat("##amount", &percent, 0.0f, 100.0f, "%.0f%%"))
            {
                target.channelAmounts[channel] = std::clamp(percent / 100.0f, 0.0f, 1.0f);
            }

            ImGui::PopID();
        }
    }

    // Paint canvases: where strokes store their paint.
    void DrawStorageSection(AccumulationBrushShapes::Target& target, float radius)
    {
        using AccumulationBrushShapes::Storage;
        InspectorLayout::TextUnformatted("Store in:");
        ImGui::SameLine();

        if(ImGui::RadioButton("Auto", target.storage == Storage::Auto))
        {
            target.storage = Storage::Auto;
        }

        ImGui::SameLine();

        if(ImGui::RadioButton("Canvas", target.storage == Storage::Canvas))
        {
            target.storage = Storage::Canvas;
        }

        ImGui::SameLine();

        if(ImGui::RadioButton("Volume", target.storage == Storage::Volume))
        {
            target.storage = Storage::Volume;
        }

        const bool canvas = AccumulationBrushShapes::StrokeUsesCanvas(target, radius);
        InspectorLayout::TextLine("%s", canvas ?
            "This brush paints canvases: 2 mm detail on the surface it starts on (leaks, streaks, glass). Snow and ice go to "
            "the volume." :
            "This brush paints the volume: 6.25 cm voxels that wrap around objects.");
        InspectorLayout::TextDisabled("Auto: canvases below 25 cm radius, the volume above.");
    }
}

void Editor::DrawAccumulationBrushWindow(IDemoScene& scene, const ProjectPaths& projectPaths, const ProjectAssetRegistry& registry)
{
    AccumulationBrushState& brush = m_accumulationBrush;

    if(!brush.windowOpen)
    {
        brush.armed = false;
        brush.tipTexturesListed = false;
        return;
    }

    if(!brush.tipTexturesListed)
    {
        brush.tipTextures = ListTipTextures(projectPaths, registry);
        brush.tipTexturesListed = true;
    }

    // The panel's smallest useful size (presets, sections and the stroke preview strip). The window's ID changed with the
    // smaller layout (2026-12-23), so a size saved by the old, larger layout does not carry over.
    ImGui::SetNextWindowSizeConstraints(ImVec2(400.0f, 360.0f), ImVec2(FLT_MAX, FLT_MAX));
    ImGui::SetNextWindowSize(ImVec2(440.0f, 470.0f), ImGuiCond_FirstUseEver);

    if(!ImGui::Begin("Accumulation Paint##compact", &brush.windowOpen))
    {
        ImGui::End();
        return;
    }

    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    const bool editable = owner && !owner->IsArchiveActivation() && !IsSceneEditingLocked();

    if(!editable)
    {
        brush.armed = false;
        ImGui::TextWrapped("Painting needs an open scene outside Play.");
    }

    ImGui::BeginDisabled(!editable);

    if(InspectorLayout::Checkbox("Paint (drag in the viewport)", &brush.armed) && brush.armed)
    {
        m_decalPlacement = DecalPlacementState{};
    }

    ImGui::EndDisabled();
    ImGui::SameLine();
    InspectorLayout::TextDisabled("Alt + wheel: size. Ctrl: one object. X: paint / erase. Shift: erase.");

    // Stage 1: the brush panel, with this tool's sections.
    AccumulationBrushShapes::Target& target = brush.target;
    Brush::PanelClient client;
    client.presetsFileName = "AccumulationBrushPresets.json";
    client.inkColor = PreviewInk(target);
    client.savePreset = [&target]() { return AccumulationBrushShapes::ToJson(target); };
    client.applyPreset = [&target, &brush](const nlohmann::json& json)
    {
        target = AccumulationBrushShapes::TargetFromJson(json);
        brush.panel.tool = target.erase ? Brush::Tool::Erase : Brush::Tool::Paint;
    };
    client.tipTextures = brush.tipTextures;
    client.loadTip = [&brush, &projectPaths, &registry](const Brush::Settings& settings)
    {
        const std::string key = TipCacheKey(settings);
        const auto cached = brush.tipCache.find(key);

        if(cached != brush.tipCache.end())
        {
            return cached->second;
        }

        std::shared_ptr<const Brush::TipImage> tip = LoadTipTexture(settings, projectPaths, registry);

        if(!tip)
        {
            brush.status = "The tip texture could not be loaded: " + settings.tipTexture;
        }

        brush.tipCache.emplace(key, tip);
        return tip;
    };
    client.sections.push_back({"Channels", nullptr, [&target]() { DrawChannelsSection(target); }});
    client.sections.push_back({"Object Lock", &target.objectLock, []()
    {
        ImGui::TextWrapped("Each stroke paints only the object it starts on: objects in front are passed through, and dragging "
            "off it lays nothing. Holding Ctrl when a stroke starts does the same for that stroke.");
    }});
    client.sections.push_back({"Storage", nullptr, [&target, &brush]() { DrawStorageSection(target, brush.settings.radius); }});
    client.sections.push_back({"Erase", nullptr, [&target, &brush]()
    {
        ImGui::TextWrapped("The Erase tool (the switch at the top, X, or Shift held when a stroke starts) removes deposits with "
            "the brush's tip, size, hardness and spacing: canvas paint always, volume paint when the stroke is a volume stroke "
            "(Storage).");

        if(ImGui::RadioButton("Selected channels (Channels)", !target.eraseAllChannels))
        {
            target.eraseAllChannels = false;
        }

        if(ImGui::RadioButton("All channels", target.eraseAllChannels))
        {
            target.eraseAllChannels = true;
        }

        float percent = brush.settings.eraseFlow * 100.0f;

        if(SliderInput::SliderFloat("Erase strength", &percent, 1.0f, 100.0f, "%.0f%%"))
        {
            brush.settings.eraseFlow = std::clamp(percent / 100.0f, 0.01f, 1.0f);
        }
    }});
    Brush::DrawPanel(brush.panel, brush.settings, client);
    // The tool decides the dabs (Target::erase follows it, so presets save it and the preview inks it red).
    target.erase = brush.panel.tool == Brush::Tool::Erase;

    // Stage 2: history.
    ImGui::Separator();
    ImGui::BeginDisabled(brush.undo.empty() || brush.stroking);

    if(InspectorLayout::Button("Undo stroke"))
    {
        UndoAccumulationStroke(scene, false);
    }

    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(brush.redo.empty() || brush.stroking);

    if(InspectorLayout::Button("Redo stroke"))
    {
        UndoAccumulationStroke(scene, true);
    }

    ImGui::EndDisabled();
    ImGui::SameLine();
    InspectorLayout::TextDisabled("%zu / %zu", brush.undo.size(), brush.redo.size());

    // Stage 3: the volume's use against its caps.
    const Accumulation::Store::Statistics store = owner && owner->m_runtime ? owner->m_runtime->GetAccumulation().GetStatistics() :
        Accumulation::Store::Statistics{};
    const std::uint32_t pages = store.bricks + store.snowPages;
    const float megabytes = static_cast<float>(pages) * static_cast<float>(Accumulation::PageBytes) / (1024.0f * 1024.0f);
    const float poolMegabytes = static_cast<float>(Accumulation::PoolPages) * static_cast<float>(Accumulation::PageBytes) /
        (1024.0f * 1024.0f);
    const Accumulation::CanvasStore::Statistics canvases = owner && owner->m_runtime ?
        owner->m_runtime->GetCanvases().GetStatistics() : Accumulation::CanvasStore::Statistics{};
    InspectorLayout::Text("Bricks %u (snow pages %u), canvas tiles %u / %u", store.bricks, store.snowPages, canvases.tiles,
        Accumulation::CanvasTileCapacity);
    ImGui::ProgressBar(megabytes / poolMegabytes, ImVec2(-1.0f, 0.0f), (std::to_string(static_cast<int>(megabytes)) + " / " +
        std::to_string(static_cast<int>(poolMegabytes)) + " MB").c_str());

    if(owner && owner->HasUnsavedAccumulation())
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Unsaved paint: saved with the scene (Ctrl+S).");
    }

    if(!brush.status.empty())
    {
        InspectorLayout::TextLine("%s", brush.status.c_str());
    }

    ImGui::End();
}

bool Editor::HandleAccumulationBrushInput(IDemoScene& scene)
{
    AccumulationBrushState& brush = m_accumulationBrush;
    const Brush::Settings& settings = brush.settings;
    brush.hover.reset();
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!brush.armed || !owner || owner->IsArchiveActivation() || IsSceneEditingLocked())
    {
        if(brush.stroking && owner)
        {
            FinishAccumulationStroke(*owner);
        }

        return false;
    }

    // Stage 1: the cursor's surface point.
    const ImGuiIO& io = ImGui::GetIO();
    const float width = m_viewportImage.size.x;
    const float height = m_viewportImage.size.y;
    const ImVec2 mouse(io.MousePos.x - m_viewportImage.position.x, io.MousePos.y - m_viewportImage.position.y);
    const bool inside = width > 0.0f && height > 0.0f && mouse.x >= 0.0f && mouse.y >= 0.0f && mouse.x < width && mouse.y < height;
    const bool busy = !m_viewportHovered || m_sceneOperationPending || m_cameraLooking || m_panLeftHeld ||
        ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle) ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) || ImGuizmo::IsUsing();
    // Alt + mouse wheel sizes the brush (the viewport camera takes no wheel, and the viewport window takes no inputs, so nothing
    // else moves with it).
    Brush::HandleRadiusWheel(brush.panel, brush.settings, inside && m_viewportHovered);

    // X switches Paint / Erase (E is the gizmo's Rotate and the fly camera's up; X has no viewport binding).
    if(inside && m_viewportHovered && !brush.stroking && !io.WantTextInput && !io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_X, false))
    {
        brush.panel.tool = brush.panel.tool == Brush::Tool::Erase ? Brush::Tool::Paint : Brush::Tool::Erase;
        brush.target.erase = brush.panel.tool == Brush::Tool::Erase;
    }

    // Smoothing: during a stroke the brush trails the cursor.
    brush.smoothedMouse = brush.stroking ? Brush::SmoothCursor(settings, brush.smoothedMouse, mouse) : mouse;

    // A locked stroke (Ctrl or Object Lock at its start) finds only its object's surface: anything in front of it is passed
    // through, and dragging off the object lays no dabs.
    Vector3 point;
    Vector3 normal;
    std::size_t hitSlot = 0;
    const std::size_t* onlySlot = brush.stroking && brush.lockedSlot ? &*brush.lockedSlot : nullptr;
    const bool onSurface = inside && !busy &&
        RaycastViewportSurface(scene, brush.smoothedMouse, point, normal, &hitSlot, onlySlot);

    if(onSurface)
    {
        brush.hover = std::make_pair(point, normal);
    }

    // Stage 2: the stroke starts on a press over a surface and ends on release.
    if(brush.stroking && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        FinishAccumulationStroke(*owner);
        return onSurface;
    }

    if(!brush.stroking)
    {
        if(!onSurface || !ImGui::IsMouseClicked(ImGuiMouseButton_Left))
        {
            return onSurface;
        }

        brush.stroking = true;
        brush.lastDab.reset();
        brush.lockedSlot = io.KeyCtrl || brush.target.objectLock ? std::optional<std::size_t>(hitSlot) : std::nullopt;
        brush.strokeErase = brush.panel.tool == Brush::Tool::Erase || io.KeyShift;
        // Paint canvases: the stroke's store is decided once, by the brush's size now.
        brush.strokeCanvas = AccumulationBrushShapes::StrokeUsesCanvas(brush.target, settings.radius);
        brush.stroke = AccumulationStroke{};
        brush.stroke.runtimeIdentity = owner->GetRuntimeIdentity();
        brush.strokeKeys.clear();
    }

    if(!onSurface)
    {
        return true;
    }

    // Stage 3: the dabs. The bricks a dab may change are copied first (only the ones this stroke has not copied yet), so undo
    // restores exactly what the stroke touched.
    // The stroke's tool: the eraser's flow and an erasing target.
    const Brush::Tool tool = brush.strokeErase ? Brush::Tool::Erase : Brush::Tool::Paint;
    const Brush::Settings dabSettings = Brush::SettingsForTool(settings, tool);
    AccumulationBrushShapes::Target dabTarget = brush.target;
    dabTarget.erase = brush.strokeErase;
    const auto cachedTip = brush.tipCache.find(TipCacheKey(settings));
    const std::shared_ptr<const Brush::TipImage> tip = settings.tipTexture.empty() ? nullptr :
        settings.tipTexture.starts_with(Brush::BuiltInTipPrefix) ? Brush::BuiltInTip(settings.tipTexture) :
        cachedTip != brush.tipCache.end() ? cachedTip->second : nullptr;
    const double now = ImGui::GetTime();

    const auto layDab = [&](const Vector3& at, const Vector3& atNormal, ImVec2 atMouse)
    {
        const std::optional<Vector3> strokeDirection = brush.lastDab ? std::optional<Vector3>(at - *brush.lastDab) : std::nullopt;
        const std::vector<Brush::Sample> samples = Brush::MakeDab(dabSettings, at, atNormal, strokeDirection, brush.dabCount,
            tip.get(), AccumulationBrushShapes::MinimumSampleRadius(brush.strokeCanvas));

        // Paint canvases: a canvas stroke's dry channels (and every eraser) go to the canvases; the snapshot keeps each tile as
        // it was before this stroke first changed it.
        if(brush.strokeCanvas || dabTarget.erase)
        {
            const std::vector<Accumulation::CanvasDab> canvasDabs = AccumulationBrushShapes::ToCanvasDabs(samples, dabTarget,
                settings.buildUp, at, atNormal);

            if(!owner->PaintCanvases(std::span<const Accumulation::CanvasDab>(canvasDabs), &brush.stroke.canvas))
            {
                brush.status = "This scene's paint is not loaded.";
                return false;
            }
        }

        // The volume's part: everything for a volume stroke, snow and ice alone for a canvas stroke.
        const std::vector<Accumulation::Splat> dab = brush.strokeCanvas ?
            AccumulationBrushShapes::ToVolumeOnlySplats(samples, dabTarget, settings.buildUp) :
            AccumulationBrushShapes::ToSplats(samples, dabTarget, settings.buildUp);
        std::vector<std::uint64_t> newKeys;

        for(const std::uint64_t key : Accumulation::Store::KeysTouchedBy(std::span<const Accumulation::Splat>(dab)))
        {
            if(brush.strokeKeys.insert(key).second)
            {
                newKeys.push_back(key);
            }
        }

        Accumulation::BrickSet before;

        if(!owner->CopyAccumulation(newKeys, before))
        {
            brush.status = "This scene's paint is not loaded.";
            return false;
        }

        for(auto& [key, brick] : before)
        {
            brush.stroke.before.emplace(key, std::move(brick));
        }

        brush.stroke.keys.insert(brush.stroke.keys.end(), newKeys.begin(), newKeys.end());
        owner->PaintAccumulation(std::span<const Accumulation::Splat>(dab));
        brush.lastDab = at;
        brush.lastDabMouse = atMouse;
        brush.lastDabTime = now;
        ++brush.dabCount;
        return true;
    };

    // The stroke's first dab.
    if(!brush.lastDab)
    {
        layDab(point, normal, brush.smoothedMouse);
        return true;
    }

    if(!Brush::DabDue(settings, brush.lastDab, point))
    {
        // Held still (or moving less than the spacing): with build-up on, the brush keeps adding at the cursor, like an
        // airbrush. Splatter-like presets (build-up off) lay nothing more.
        if(settings.buildUp && now - brush.lastDabTime >= 1.0 / Brush::HeldDabsPerSecond)
        {
            layDab(point, normal, brush.smoothedMouse);
        }

        return true;
    }

    // A fast stroke: the cursor moved several spacings since the last dab. The path between is filled at the spacing, each step
    // found on the surface under its own point of the cursor's path (steps over no surface, or off a locked object, lay
    // nothing), so a quick flick paints a line instead of a few far-apart dabs.
    const float spacingDistance = settings.spacingEnabled ? (std::max)(settings.radius * settings.spacing, 1.0e-3f) : 0.0f;
    const float travelled = (point - *brush.lastDab).Length();

    if(spacingDistance > 0.0f && travelled > spacingDistance * 1.5f)
    {
        const ImVec2 from = brush.lastDabMouse;
        const ImVec2 to = brush.smoothedMouse;
        const int steps = (std::min)(static_cast<int>(travelled / spacingDistance) * 2, Brush::PathDabsPerFrameLimit * 2);
        int laid = 0;

        for(int step = 1; step < steps && laid < Brush::PathDabsPerFrameLimit - 1; ++step)
        {
            const float t = static_cast<float>(step) / static_cast<float>(steps);
            const ImVec2 between(from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t);
            Vector3 stepPoint;
            Vector3 stepNormal;

            if(!RaycastViewportSurface(scene, between, stepPoint, stepNormal, nullptr, onlySlot) ||
                !Brush::DabDue(settings, brush.lastDab, stepPoint))
            {
                continue;
            }

            if(!layDab(stepPoint, stepNormal, between))
            {
                return true;
            }

            ++laid;
        }
    }

    layDab(point, normal, brush.smoothedMouse);
    return true;
}

void Editor::FinishAccumulationStroke(FileBackedDemoScene& owner)
{
    AccumulationBrushState& brush = m_accumulationBrush;
    brush.stroking = false;
    brush.lastDab.reset();
    brush.lockedSlot.reset();

    if((brush.stroke.keys.empty() && brush.stroke.canvas.keys.empty()) || owner.GetRuntimeIdentity() != brush.stroke.runtimeIdentity)
    {
        brush.stroke = AccumulationStroke{};
        brush.strokeKeys.clear();
        return;
    }

    std::sort(brush.stroke.keys.begin(), brush.stroke.keys.end());
    owner.CopyAccumulation(brush.stroke.keys, brush.stroke.after);
    owner.CopyCanvasTiles(brush.stroke.canvas.keys, brush.stroke.canvasAfter);
    brush.undo.push_back(std::move(brush.stroke));
    brush.redo.clear();

    if(brush.undo.size() > StrokeHistoryLimit)
    {
        brush.undo.pop_front();
    }

    brush.stroke = AccumulationStroke{};
    brush.strokeKeys.clear();
    brush.status.clear();
}

bool Editor::UndoAccumulationStroke(IDemoScene& scene, bool redo)
{
    AccumulationBrushState& brush = m_accumulationBrush;
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    std::deque<AccumulationStroke>& from = redo ? brush.redo : brush.undo;
    std::deque<AccumulationStroke>& to = redo ? brush.undo : brush.redo;

    if(!owner || brush.stroking || from.empty())
    {
        return false;
    }

    // Strokes of another scene (or an earlier load of this one) no longer apply.
    if(from.back().runtimeIdentity != owner->GetRuntimeIdentity())
    {
        brush.undo.clear();
        brush.redo.clear();
        brush.status = "The brush history was cleared: the scene changed.";
        return false;
    }

    AccumulationStroke stroke = std::move(from.back());
    from.pop_back();

    if(!owner->RestoreAccumulation(stroke.keys, redo ? stroke.after : stroke.before) ||
        !owner->RestoreCanvasTiles(stroke.canvas.keys, redo ? stroke.canvasAfter : stroke.canvas.before))
    {
        brush.status = "This scene's paint is not loaded.";
        return false;
    }

    to.push_back(std::move(stroke));
    return true;
}

void Editor::DrawAccumulationBrushOverlay(ImDrawList& draw, const Matrix4& viewProjection, ImVec2 origin, ImVec2 size) const
{
    const AccumulationBrushState& brush = m_accumulationBrush;

    if(!brush.armed || !brush.hover)
    {
        return;
    }

    // The tip's outline in the surface's plane (an ellipse when not round, turned by its angle), and a short normal.
    const auto& [centre, normal] = *brush.hover;
    const Brush::TipAxes axes = Brush::TipAxesOn(brush.settings, normal);
    const ViewportLineClip::ScreenPoint screenOrigin{origin.x, origin.y};
    const ViewportLineClip::ScreenPoint screenSize{size.x, size.y};
    // The eraser's outline is red: the Erase tool, Shift held before a stroke, or an erasing stroke.
    const bool erasing = brush.stroking ? brush.strokeErase : brush.panel.tool == Brush::Tool::Erase || ImGui::GetIO().KeyShift;
    const ImU32 color = erasing ? IM_COL32(255, 120, 120, 230) : IM_COL32(120, 220, 255, 230);
    constexpr int Segments = 40;

    for(int segment = 0; segment < Segments; ++segment)
    {
        const float angle0 = 2.0f * std::numbers::pi_v<float> * static_cast<float>(segment) / Segments;
        const float angle1 = 2.0f * std::numbers::pi_v<float> * static_cast<float>(segment + 1) / Segments;
        const Vector3 start = centre + axes.longAxis * std::cos(angle0) + axes.shortAxis * std::sin(angle0);
        const Vector3 end = centre + axes.longAxis * std::cos(angle1) + axes.shortAxis * std::sin(angle1);

        if(const auto line = ViewportLineClip::Project(viewProjection, start, end, screenOrigin, screenSize))
        {
            draw.AddLine(ImVec2(line->start[0], line->start[1]), ImVec2(line->end[0], line->end[1]), color, 2.0f);
        }
    }

    if(const auto line = ViewportLineClip::Project(viewProjection, centre, centre + normal * (brush.settings.radius * 0.5f),
        screenOrigin, screenSize))
    {
        draw.AddLine(ImVec2(line->start[0], line->start[1]), ImVec2(line->end[0], line->end[1]), color, 1.5f);
    }

    // The radius readout beside the cursor for a moment after an Alt + mouse wheel change, and the lock while a locked stroke
    // runs.
    std::string readout = Brush::RadiusReadout(brush.panel, brush.settings);

    if(brush.stroking && brush.lockedSlot)
    {
        readout += readout.empty() ? "Locked to one object" : "  (locked to one object)";
    }

    if(!readout.empty())
    {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const ImVec2 textSize = ImGui::CalcTextSize(readout.c_str());
        const ImVec2 position(mouse.x + 18.0f, mouse.y + 18.0f);
        draw.AddRectFilled(ImVec2(position.x - 4.0f, position.y - 2.0f),
            ImVec2(position.x + textSize.x + 4.0f, position.y + textSize.y + 2.0f), IM_COL32(0, 0, 0, 170), 3.0f);
        draw.AddText(position, IM_COL32(235, 235, 235, 255), readout.c_str());
    }
}

void Editor::DrawDecalBudgetReadout(const IDemoScene& scene, ImDrawList& draw, ImVec2 origin) const
{
    const EditorViewMode mode = GetViewportViewMode();

    if(mode != EditorViewMode::Decals && mode != EditorViewMode::Accumulation)
    {
        return;
    }

    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);
    const FileSceneRuntime* runtime = owner ? owner->m_runtime.get() : nullptr;
    std::vector<std::string> lines;

    if(mode == EditorViewMode::Decals)
    {
        const std::uint32_t runtimeDecals = runtime ? runtime->GetRuntimeDecalCount() : 0u;
        const std::uint32_t placed = m_decalResidentCount > runtimeDecals ? m_decalResidentCount - runtimeDecals : 0u;
        lines.push_back("Placed decals " + std::to_string(placed) + " / " + std::to_string(DecalLimits::PlacedCapacity));
        lines.push_back("Runtime decals " + std::to_string(runtimeDecals) + " / " + std::to_string(DecalLimits::RuntimeCapacity));
        lines.push_back("Cells " + std::to_string(m_decalCellStatistics.occupiedCells) + ", crowded (" +
            std::to_string(DecalLimits::DecalsPerCellWarning) + "+) " + std::to_string(m_decalCellStatistics.crowdedCells) +
            ", entries over " + std::to_string(DecalLimits::DecalsPerCell) + ": " +
            std::to_string(m_decalCellStatistics.droppedEntries));
        lines.push_back("Color: decals per 1 m cell, blue 1 to red 32");
    }
    else
    {
        const Accumulation::Store::Statistics store = runtime ? runtime->GetAccumulation().GetStatistics() :
            Accumulation::Store::Statistics{};
        const std::uint32_t pages = store.bricks + store.snowPages;
        lines.push_back("Bricks " + std::to_string(store.bricks) + ", snow pages " + std::to_string(store.snowPages));
        lines.push_back("Pool " + std::to_string(pages * Accumulation::PageBytes / (1024u * 1024u)) + " / " +
            std::to_string(Accumulation::PoolBytes / (1024u * 1024u)) + " MB (" + std::to_string(pages) + " / " +
            std::to_string(Accumulation::PageCap) + " pages)");
        lines.push_back("Grime brown, soot black, dust tan, wet blue, snow white, ice cyan; grid 50 cm bricks");
    }

    // Top-left of the viewport, below the toolbar, on a dark backing.
    const float lineHeight = ImGui::GetTextLineHeightWithSpacing();
    ImVec2 position(origin.x + 10.0f, origin.y + 10.0f + ImGui::GetFrameHeightWithSpacing());
    float width = 0.0f;

    for(const std::string& line : lines)
    {
        width = (std::max)(width, ImGui::CalcTextSize(line.c_str()).x);
    }

    draw.AddRectFilled(ImVec2(position.x - 6.0f, position.y - 4.0f),
        ImVec2(position.x + width + 6.0f, position.y + lineHeight * static_cast<float>(lines.size()) + 2.0f),
        IM_COL32(0, 0, 0, 170), 4.0f);

    for(const std::string& line : lines)
    {
        draw.AddText(position, IM_COL32(235, 235, 235, 255), line.c_str());
        position.y += lineHeight;
    }
}
