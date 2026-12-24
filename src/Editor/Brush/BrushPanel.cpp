#include "Editor/Brush/BrushPanel.h"
#include "Editor/SliderInput.h"

#include "Platform/Windows/EditorDistributionPaths.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <numbers>
#include <optional>
#include <sstream>

namespace Brush
{
    namespace
    {
        // The preview strip's and the thumbnails' size in cells, and the brush radius in cells there.
        constexpr int PreviewWidth = 144;
        constexpr int PreviewHeight = 24;
        constexpr float PreviewCellsPerRadius = 5.0f;
        // The stroke preview is drawn at most this wide (pixels), so it stays a thin strip in a wide window.
        constexpr float PreviewMaximumWidth = 288.0f;
        constexpr int ThumbnailCells = 28;
        constexpr float ThumbnailCellsPerRadius = 6.0f;
        constexpr float ThumbnailSize = 52.0f;
        constexpr float SectionsHeight = 230.0f;
        constexpr ImU32 WallColor = IM_COL32(141, 141, 135, 255);
        // How long the radius readout stays after an Alt + mouse wheel change (seconds).
        constexpr double RadiusReadoutSeconds = 1.2;

        // The brush's own sections, in the list's order (the client's follow).
        enum class OwnSection : int
        {
            TipShape,
            Scattering,
            Streaks,
            BuildUp,
            Smoothing,
            Count
        };

        constexpr const char* OwnSectionNames[static_cast<int>(OwnSection::Count)] = {"Brush Tip Shape", "Scattering", "Streaks",
            "Build-up", "Smoothing"};

        bool* OwnSectionSwitch(Settings& settings, OwnSection section)
        {
            switch(section)
            {
                case OwnSection::Scattering:
                    return &settings.scatterEnabled;
                case OwnSection::Streaks:
                    return &settings.streaksEnabled;
                case OwnSection::BuildUp:
                    return &settings.buildUp;
                case OwnSection::Smoothing:
                    return &settings.smoothingEnabled;
                default:
                    return nullptr;
            }
        }

        std::filesystem::path PresetsPath(const PanelClient& client)
        {
            return EditorDistributionPaths::EditorSettingsDirectory() / client.presetsFileName;
        }

        void LoadPresets(PanelState& state, const PanelClient& client)
        {
            state.userPresets.clear();
            std::ifstream file(PresetsPath(client), std::ios::binary);

            if(!file)
            {
                return;
            }

            std::stringstream text;
            text << file.rdbuf();
            std::string error;
            state.userPresets = ParsePresets(text.str(), error);

            if(!error.empty())
            {
                state.status = PresetsPath(client).string() + ": " + error + " (left as it is until a preset is saved).";
            }
        }

        void SavePresets(PanelState& state, const PanelClient& client)
        {
            std::error_code error;
            std::filesystem::create_directories(PresetsPath(client).parent_path(), error);
            std::ofstream file(PresetsPath(client), std::ios::binary | std::ios::trunc);
            file << SerializePresets(state.userPresets);

            if(!file)
            {
                state.status = "The brush presets could not be saved to " + PresetsPath(client).string() + ".";
            }
        }

        ImU32 Blend(ImU32 from, ImU32 to, float amount)
        {
            const float t = std::clamp(amount, 0.0f, 1.0f);
            int channels[4];

            for(int shift = 0, index = 0; index < 4; shift += 8, ++index)
            {
                const float a = static_cast<float>((from >> shift) & 0xFFu);
                const float b = static_cast<float>((to >> shift) & 0xFFu);
                channels[index] = static_cast<int>(a + (b - a) * t + 0.5f);
            }

            return IM_COL32(channels[0], channels[1], channels[2], channels[3]);
        }

        // The CPU image as cells over the rectangle (the wall first, then the cells with any coverage).
        void DrawImage(ImDrawList& draw, const PreviewImage& image, ImU32 ink, ImVec2 minimum, ImVec2 maximum)
        {
            draw.AddRectFilled(minimum, maximum, WallColor);
            const float cellWidth = (maximum.x - minimum.x) / static_cast<float>(image.width);
            const float cellHeight = (maximum.y - minimum.y) / static_cast<float>(image.height);

            for(int y = 0; y < image.height; ++y)
            {
                for(int x = 0; x < image.width; ++x)
                {
                    const float coverage = image.coverage[static_cast<std::size_t>(y * image.width + x)];

                    if(coverage <= 0.004f)
                    {
                        continue;
                    }

                    const ImVec2 start(minimum.x + cellWidth * static_cast<float>(x),
                        minimum.y + cellHeight * static_cast<float>(y));
                    draw.AddRectFilled(start, ImVec2(start.x + cellWidth + 0.5f, start.y + cellHeight + 0.5f),
                        Blend(WallColor, ink, coverage));
                }
            }
        }

        // The tip's angle and roundness, drawn as the tip's outline in a circle. Dragging the long axis's handle turns the
        // tip; dragging the short axis's handle changes its roundness.
        void AngleRoundnessWidget(Settings& settings)
        {
            const float size = 76.0f;
            const ImVec2 corner = ImGui::GetCursorScreenPos();
            ImGui::InvisibleButton("##tipWidget", ImVec2(size, size));
            ImDrawList& draw = *ImGui::GetWindowDrawList();
            const ImVec2 centre(corner.x + size * 0.5f, corner.y + size * 0.5f);
            const float radius = size * 0.42f;
            const float angle = settings.angleDegrees * std::numbers::pi_v<float> / 180.0f;
            const ImVec2 longAxis(std::cos(angle), -std::sin(angle));
            const ImVec2 shortAxis(-longAxis.y, longAxis.x);
            const float shortRadius = radius * std::clamp(settings.roundness, 0.1f, 1.0f);
            const ImVec2 longHandle(centre.x + longAxis.x * radius, centre.y + longAxis.y * radius);
            const ImVec2 shortHandle(centre.x + shortAxis.x * shortRadius, centre.y + shortAxis.y * shortRadius);
            ImGuiStorage& storage = *ImGui::GetStateStorage();
            const ImGuiID handleKey = ImGui::GetID("##tipWidgetHandle");

            // Stage 1: a press grabs the nearer handle; the drag moves it.
            if(ImGui::IsItemActivated())
            {
                const ImVec2 mouse = ImGui::GetIO().MousePos;
                const float toLong = std::hypot(mouse.x - longHandle.x, mouse.y - longHandle.y);
                const float toShort = std::hypot(mouse.x - shortHandle.x, mouse.y - shortHandle.y);
                storage.SetInt(handleKey, toShort < toLong ? 2 : 1);
            }

            if(ImGui::IsItemActive())
            {
                const ImVec2 mouse = ImGui::GetIO().MousePos;
                const ImVec2 offset(mouse.x - centre.x, mouse.y - centre.y);

                if(storage.GetInt(handleKey, 1) == 1)
                {
                    settings.angleDegrees = std::round(std::atan2(-offset.y, offset.x) * 180.0f / std::numbers::pi_v<float>);
                }
                else
                {
                    const float along = std::abs(offset.x * shortAxis.x + offset.y * shortAxis.y);
                    settings.roundness = std::clamp(along / radius, 0.1f, 1.0f);
                }
            }

            // Stage 2: the circle, the tip's outline and its two handles.
            draw.AddCircle(centre, radius, IM_COL32(150, 150, 150, 255), 48, 1.0f);
            constexpr int Segments = 48;
            ImVec2 points[Segments];

            for(int segment = 0; segment < Segments; ++segment)
            {
                const float t = 2.0f * std::numbers::pi_v<float> * static_cast<float>(segment) / Segments;
                points[segment] = ImVec2(centre.x + longAxis.x * std::cos(t) * radius + shortAxis.x * std::sin(t) * shortRadius,
                    centre.y + longAxis.y * std::cos(t) * radius + shortAxis.y * std::sin(t) * shortRadius);
            }

            draw.AddPolyline(points, Segments, IM_COL32(120, 220, 255, 255), ImDrawFlags_Closed, 1.5f);
            draw.AddLine(centre, longHandle, IM_COL32(120, 220, 255, 200), 1.0f);
            draw.AddCircleFilled(longHandle, 4.0f, IM_COL32(240, 240, 240, 255));
            draw.AddCircleFilled(shortHandle, 4.0f, IM_COL32(255, 190, 90, 255));

            if(ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Drag the white handle to turn the tip, the orange one to change its roundness.");
            }
        }

        // A 0-1 value shown and edited as a percentage.
        void PercentSlider(const char* label, float& value, float minimum, float maximum)
        {
            float percent = value * 100.0f;

            if(SliderInput::SliderFloat(label, &percent, minimum * 100.0f, maximum * 100.0f, "%.0f%%"))
            {
                value = std::clamp(percent / 100.0f, minimum, maximum);
            }
        }

        // The tip's image: Round (none), the built-in tips, then the client's textures; with a texture, the channel it reads
        // and whether it is inverted.
        void DrawTipImage(Settings& settings, const PanelClient& client)
        {
            std::string label = "Round";

            if(settings.tipTexture.starts_with(BuiltInTipPrefix))
            {
                label = settings.tipTexture.substr(BuiltInTipPrefix.size());
            }
            else if(!settings.tipTexture.empty())
            {
                label = settings.tipTexture;

                for(const auto& [name, reference] : client.tipTextures)
                {
                    if(reference == settings.tipTexture)
                    {
                        label = name;
                    }
                }
            }

            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.6f);

            if(ImGui::BeginCombo("Tip", label.c_str()))
            {
                if(ImGui::Selectable("Round", settings.tipTexture.empty()))
                {
                    settings.tipTexture.clear();
                }

                for(const std::string& name : BuiltInTipNames())
                {
                    const std::string reference = std::string(BuiltInTipPrefix) + name;

                    if(ImGui::Selectable(name.c_str(), settings.tipTexture == reference))
                    {
                        settings.tipTexture = reference;
                    }
                }

                if(!client.tipTextures.empty())
                {
                    ImGui::Separator();
                    ImGui::TextDisabled("Textures");
                }

                for(const auto& [name, reference] : client.tipTextures)
                {
                    ImGui::PushID(reference.c_str());

                    if(ImGui::Selectable(name.c_str(), settings.tipTexture == reference))
                    {
                        settings.tipTexture = reference;
                    }

                    ImGui::PopID();
                }

                ImGui::EndCombo();
            }

            if(!settings.tipTexture.empty() && !settings.tipTexture.starts_with(BuiltInTipPrefix))
            {
                constexpr const char* ChannelNames[] = {"Alpha", "Red", "Luminance"};
                int channel = static_cast<int>(settings.tipChannel);
                ImGui::SetNextItemWidth(120.0f);

                if(ImGui::Combo("Channel", &channel, ChannelNames, 3))
                {
                    settings.tipChannel = static_cast<TipChannel>(channel);
                }

                ImGui::SameLine();
                ImGui::Checkbox("Invert", &settings.tipInvert);
            }
        }

        void DrawTipShape(Settings& settings, const PanelState& state, const PanelClient& client)
        {
            DrawTipImage(settings, client);

            // Size: a slider in metres and a field in centimetres (Alt + mouse wheel changes the same value).
            ImGui::TextUnformatted("Size (Alt + mouse wheel)");
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.6f);
            SliderInput::SliderFloat("##size", &settings.radius, MinimumRadius, MaximumRadius, "%.3f m", ImGuiSliderFlags_Logarithmic);
            ImGui::SameLine();
            float centimetres = settings.radius * 100.0f;
            ImGui::SetNextItemWidth(-FLT_MIN);

            if(ImGui::InputFloat("##sizeCentimetres", &centimetres, 0.0f, 0.0f, "%.1f cm"))
            {
                settings.radius = std::clamp(centimetres / 100.0f, MinimumRadius, MaximumRadius);
            }

            ImGui::Checkbox("Flip X", &settings.flipX);
            ImGui::SameLine();
            ImGui::Checkbox("Flip Y", &settings.flipY);
            ImGui::BeginGroup();
            ImGui::SetNextItemWidth(110.0f);

            if(ImGui::InputFloat("Angle", &settings.angleDegrees, 1.0f, 15.0f, "%.0f deg"))
            {
                settings.angleDegrees = std::remainder(settings.angleDegrees, 360.0f);
            }

            ImGui::SetNextItemWidth(110.0f);
            PercentSlider("Roundness", settings.roundness, 0.1f, 1.0f);
            ImGui::EndGroup();
            ImGui::SameLine();
            AngleRoundnessWidget(settings);
            // A tip image sets its own edges: hardness shapes only the round tip.
            ImGui::BeginDisabled(!settings.tipTexture.empty());
            PercentSlider("Hardness", settings.hardness, 0.0f, 0.95f);
            ImGui::EndDisabled();

            if(state.tool == Tool::Erase)
            {
                PercentSlider("Erase strength", settings.eraseFlow, 0.01f, 1.0f);
            }
            else
            {
                PercentSlider("Flow", settings.flow, 0.01f, 1.0f);
            }

            ImGui::Checkbox("Spacing", &settings.spacingEnabled);
            ImGui::SameLine();
            ImGui::BeginDisabled(!settings.spacingEnabled);
            PercentSlider("##spacing", settings.spacing, 0.05f, 2.0f);
            ImGui::EndDisabled();
        }

        void DrawOwnSection(Settings& settings, OwnSection section, const PanelState& state, const PanelClient& client)
        {
            switch(section)
            {
                case OwnSection::TipShape:
                {
                    DrawTipShape(settings, state, client);
                    break;
                }
                case OwnSection::Scattering:
                {
                    PercentSlider("Scatter", settings.scatter, 0.0f, 4.0f);
                    SliderInput::SliderInt("Count", &settings.scatterCount, 1, ScatterCountLimit);
                    PercentSlider("Size jitter", settings.sizeJitter, 0.0f, 0.9f);
                    ImGui::TextDisabled("Tips per dab, spread up to Scatter x the size.");
                    break;
                }
                case OwnSection::Streaks:
                {
                    ImGui::TextWrapped("Rain runs and leaks: each dab lays %d uneven streaks running from the tip for one to "
                        "three sizes, fading. On a floor (no \"down\" along it) the dab is the tip. Off with a texture tip.",
                        StreaksPerDab);
                    ImGui::Checkbox("Along the stroke (not down)", &settings.streaksAlongStroke);
                    break;
                }
                case OwnSection::BuildUp:
                {
                    ImGui::TextWrapped(settings.buildUp ?
                        "On: overlapping dabs add up (strokes build a deposit), and holding the brush still keeps adding, "
                        "like an airbrush." :
                        "Off: a stroke never goes past one dab's amount, however often it passes.");
                    break;
                }
                case OwnSection::Smoothing:
                {
                    PercentSlider("Smoothing", settings.smoothing, 0.0f, 0.95f);
                    ImGui::TextDisabled("The stroke trails the cursor, for steadier lines.");
                    break;
                }
                default:
                {
                    break;
                }
            }
        }

        void DrawPresetsMenu(PanelState& state, Settings& settings, const PanelClient& client)
        {
            if(!ImGui::BeginPopup("BrushPresetsMenu"))
            {
                return;
            }

            ImGui::SetNextItemWidth(180.0f);
            ImGui::InputTextWithHint("##presetName", "New preset name", state.newPresetName.data(), state.newPresetName.size());
            ImGui::SameLine();
            const std::string typedName(state.newPresetName.data());
            ImGui::BeginDisabled(typedName.empty());

            if(ImGui::Button("Save current"))
            {
                const nlohmann::json clientPart = client.savePreset ? client.savePreset() : nlohmann::json::object();
                const auto existing = std::find_if(state.userPresets.begin(), state.userPresets.end(),
                    [&typedName](const Preset& preset) { return preset.name == typedName; });

                if(existing != state.userPresets.end())
                {
                    existing->settings = settings;
                    existing->client = clientPart;
                }
                else
                {
                    state.userPresets.push_back({typedName, settings, clientPart, false});
                }

                SavePresets(state, client);
                state.thumbnails.clear();
                state.newPresetName.fill('\0');
            }

            ImGui::EndDisabled();
            ImGui::Separator();
            ImGui::TextDisabled(state.userPresets.empty() ? "No saved presets yet." : "Saved presets:");
            std::optional<std::size_t> removed;

            for(std::size_t index = 0; index < state.userPresets.size(); ++index)
            {
                ImGui::PushID(static_cast<int>(index));
                ImGui::TextUnformatted(state.userPresets[index].name.c_str());
                ImGui::SameLine(200.0f);

                if(ImGui::SmallButton("Delete"))
                {
                    removed = index;
                }

                ImGui::PopID();
            }

            if(removed)
            {
                state.userPresets.erase(state.userPresets.begin() + static_cast<std::ptrdiff_t>(*removed));
                SavePresets(state, client);
                state.thumbnails.clear();
            }

            if(ImGui::Button("Reload from disk"))
            {
                LoadPresets(state, client);
                state.thumbnails.clear();
            }

            ImGui::TextDisabled("%s", PresetsPath(client).string().c_str());
            ImGui::EndPopup();
        }

        void DrawPresetGrid(PanelState& state, Settings& settings, const PanelClient& client, const std::vector<Preset>& presets)
        {
            if(state.thumbnails.size() != presets.size())
            {
                state.thumbnails.clear();

                for(const Preset& preset : presets)
                {
                    const std::shared_ptr<const TipImage> tip = ResolveTip(preset.settings, client);
                    state.thumbnails.push_back(PreviewDab(preset.settings, ThumbnailCells, ThumbnailCells,
                        ThumbnailCellsPerRadius, tip.get()));
                }
            }

            ImGui::BeginChild("##presetGrid", ImVec2(0.0f, ThumbnailSize + ImGui::GetTextLineHeightWithSpacing() + 16.0f),
                ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);

            for(std::size_t index = 0; index < presets.size(); ++index)
            {
                const Preset& preset = presets[index];
                ImGui::PushID(static_cast<int>(index));
                ImGui::BeginGroup();
                const ImVec2 corner = ImGui::GetCursorScreenPos();
                const ImVec2 far(corner.x + ThumbnailSize, corner.y + ThumbnailSize);

                if(ImGui::InvisibleButton("##preset", ImVec2(ThumbnailSize, ThumbnailSize)))
                {
                    settings = preset.settings;

                    if(!preset.builtIn && client.applyPreset)
                    {
                        client.applyPreset(preset.client);
                    }
                }

                const bool hovered = ImGui::IsItemHovered();
                DrawImage(*ImGui::GetWindowDrawList(), state.thumbnails[index], client.inkColor, corner, far);
                ImGui::GetWindowDrawList()->AddRect(corner, far, hovered ? IM_COL32(120, 220, 255, 255) :
                    IM_COL32(70, 70, 70, 255));

                if(hovered)
                {
                    ImGui::SetTooltip("%s%s", preset.name.c_str(), preset.builtIn ? " (keeps the tool's own settings)" : "");
                }

                // The size under the thumbnail, in centimetres.
                char size[16];
                std::snprintf(size, sizeof(size), "%.0f", preset.settings.radius * 100.0f);
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (ThumbnailSize - ImGui::CalcTextSize(size).x) * 0.5f);
                ImGui::TextUnformatted(size);
                ImGui::EndGroup();
                ImGui::PopID();
                ImGui::SameLine();
            }

            ImGui::EndChild();
        }
    }

    void DrawPanel(PanelState& state, Settings& settings, const PanelClient& client)
    {
        if(!state.presetsLoaded)
        {
            LoadPresets(state, client);
            state.presetsLoaded = true;
        }

        // Stage 1: the tool. Both share everything but the flow.
        ImGui::TextUnformatted("Tool");
        ImGui::SameLine();

        for(const Tool tool : {Tool::Paint, Tool::Erase})
        {
            const bool selected = state.tool == tool;

            if(selected)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, tool == Tool::Erase ? IM_COL32(170, 70, 70, 255) : IM_COL32(40, 120, 170, 255));
            }

            if(ImGui::Button(tool == Tool::Erase ? "Erase" : "Paint", ImVec2(70.0f, 0.0f)))
            {
                state.tool = tool;
            }

            if(selected)
            {
                ImGui::PopStyleColor();
            }

            ImGui::SameLine();
        }

        ImGui::TextDisabled("X switches; hold Shift to erase one stroke.");

        // Stage 2: presets. The button's menu saves, deletes and reloads; a thumbnail applies its preset.
        std::vector<Preset> presets = BuiltInPresets();
        presets.insert(presets.end(), state.userPresets.begin(), state.userPresets.end());

        if(ImGui::Button("Brush Presets", ImVec2(110.0f, ThumbnailSize)))
        {
            ImGui::OpenPopup("BrushPresetsMenu");
        }

        DrawPresetsMenu(state, settings, client);
        ImGui::SameLine();
        DrawPresetGrid(state, settings, client, presets);

        // Stage 3: the sections (the brush's, then the client's) with their switches, and the selected one's controls.
        const int ownCount = static_cast<int>(OwnSection::Count);
        const int sectionCount = ownCount + static_cast<int>(client.sections.size());
        state.section = std::clamp(state.section, 0, sectionCount - 1);
        ImGui::BeginChild("##sections", ImVec2(170.0f, SectionsHeight), ImGuiChildFlags_Borders);

        for(int index = 0; index < sectionCount; ++index)
        {
            const bool own = index < ownCount;
            const char* name = own ? OwnSectionNames[index] : client.sections[static_cast<std::size_t>(index - ownCount)].name.c_str();
            bool* enabled = own ? OwnSectionSwitch(settings, static_cast<OwnSection>(index)) :
                client.sections[static_cast<std::size_t>(index - ownCount)].enabled;
            ImGui::PushID(index);

            if(enabled)
            {
                ImGui::Checkbox("##enabled", enabled);
            }
            else
            {
                ImGui::Dummy(ImVec2(ImGui::GetFrameHeight(), ImGui::GetFrameHeight()));
            }

            ImGui::SameLine();

            if(ImGui::Selectable(name, state.section == index, 0, ImVec2(0.0f, ImGui::GetFrameHeight())))
            {
                state.section = index;
            }

            ImGui::PopID();
        }

        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("##sectionControls", ImVec2(0.0f, SectionsHeight), ImGuiChildFlags_Borders);

        if(state.section < ownCount)
        {
            ImGui::TextUnformatted(OwnSectionNames[state.section]);
            ImGui::Separator();
            DrawOwnSection(settings, static_cast<OwnSection>(state.section), state, client);
        }
        else
        {
            const ClientSection& section = client.sections[static_cast<std::size_t>(state.section - ownCount)];
            ImGui::TextUnformatted(section.name.c_str());
            ImGui::Separator();

            if(section.draw)
            {
                section.draw();
            }
        }

        ImGui::EndChild();

        // Stage 4: the stroke preview (the tool's flow), redrawn on the CPU when the settings change.
        if(state.preview.coverage.empty() || !(state.previewSettings == settings) || state.previewTool != state.tool ||
            state.previewInk != client.inkColor)
        {
            const std::shared_ptr<const TipImage> tip = ResolveTip(settings, client);
            state.preview = PreviewStroke(SettingsForTool(settings, state.tool), PreviewWidth, PreviewHeight, PreviewCellsPerRadius,
                tip.get());
            state.previewSettings = settings;
            state.previewTool = state.tool;
            state.previewInk = client.inkColor;
        }

        const ImVec2 corner = ImGui::GetCursorScreenPos();
        const float width = (std::min)(ImGui::GetContentRegionAvail().x, PreviewMaximumWidth);
        const float height = width * static_cast<float>(PreviewHeight) / static_cast<float>(PreviewWidth);
        ImGui::Dummy(ImVec2(width, height));
        DrawImage(*ImGui::GetWindowDrawList(), state.preview, client.inkColor, corner, ImVec2(corner.x + width, corner.y + height));

        if(!state.status.empty())
        {
            ImGui::TextWrapped("%s", state.status.c_str());
        }
    }

    std::shared_ptr<const TipImage> ResolveTip(const Settings& settings, const PanelClient& client)
    {
        if(settings.tipTexture.empty())
        {
            return nullptr;
        }

        if(settings.tipTexture.starts_with(BuiltInTipPrefix))
        {
            return BuiltInTip(settings.tipTexture);
        }

        return client.loadTip ? client.loadTip(settings) : nullptr;
    }

    bool HandleRadiusWheel(PanelState& state, Settings& settings, bool viewportHovered)
    {
        const ImGuiIO& io = ImGui::GetIO();

        if(!viewportHovered || !io.KeyAlt || io.MouseWheel == 0.0f)
        {
            return false;
        }

        settings.radius = StepRadius(settings.radius, io.MouseWheel);
        state.radiusChangedAt = ImGui::GetTime();
        return true;
    }

    std::string RadiusReadout(const PanelState& state, const Settings& settings)
    {
        if(state.radiusChangedAt < 0.0 || ImGui::GetTime() - state.radiusChangedAt > RadiusReadoutSeconds)
        {
            return {};
        }

        char text[32];
        // Below 10 cm in millimetres (the 2 mm canvas tips).
        if(settings.radius < 0.1f)
        {
            std::snprintf(text, sizeof(text), "Radius %.0f mm", settings.radius * 1000.0f);
        }
        else
        {
            std::snprintf(text, sizeof(text), "Radius %.2f m", settings.radius);
        }
        return text;
    }

    ImVec2 SmoothCursor(const Settings& settings, ImVec2 previous, ImVec2 mouse)
    {
        if(!settings.smoothingEnabled)
        {
            return mouse;
        }

        const float follow = 1.0f - std::clamp(settings.smoothing, 0.0f, 0.95f);
        return ImVec2(previous.x + (mouse.x - previous.x) * follow, previous.y + (mouse.y - previous.y) * follow);
    }
}
