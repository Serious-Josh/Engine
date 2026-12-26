#include "AssetEditorTabs.h"
#include "Editor/SubstanceEditorPanel.h"

#include "MaterialDetailsPanel.h"
#include "MeshDetailsPanel.h"

#include "imgui_internal.h"

#include <algorithm>
#include <cmath>

namespace
{
    // The mockup's colours (asset editor design, Main.dc.html).
    constexpr ImU32 StripBackground = IM_COL32(25, 26, 28, 255);
    constexpr ImU32 TabBackground = IM_COL32(42, 44, 48, 255);
    constexpr ImU32 TabHovered = IM_COL32(52, 55, 60, 255);
    constexpr ImU32 TabActive = IM_COL32(66, 150, 250, 255);
    constexpr ImU32 TabText = IM_COL32(200, 204, 210, 255);
    constexpr ImU32 TabTextDim = IM_COL32(160, 164, 170, 255);
    constexpr ImU32 ActiveText = IM_COL32(255, 255, 255, 255);
    constexpr ImU32 LevelIconColor = IM_COL32(143, 197, 138, 255);
    constexpr ImU32 MaterialIconColor = IM_COL32(224, 169, 90, 255);
    constexpr ImU32 MeshIconColor = IM_COL32(127, 182, 240, 255);

    constexpr float AccentHeight = 2.0f;
    constexpr float TabGap = 2.0f;
    constexpr float TabPadding = 8.0f;
    constexpr float MinimumNameWidth = 40.0f;
    constexpr float MaximumNameWidth = 200.0f;

    // Level: a square cut into four. Material: a sphere with its equator. Mesh: an outlined cube.
    void DrawTabIcon(ImDrawList& draw, ImVec2 minimum, float size, int kind, ImU32 color)
    {
        const float scale = size / 16.0f;
        const auto point = [&](float x, float y)
        {
            return ImVec2(minimum.x + x * scale, minimum.y + y * scale);
        };
        const float thickness = (std::max)(1.0f, 1.6f * scale);

        if(kind < 0)
        {
            draw.AddRect(point(2.0f, 2.0f), point(14.0f, 14.0f), color, 0.0f, 0, thickness);
            draw.AddLine(point(2.0f, 8.0f), point(14.0f, 8.0f), color, thickness);
            draw.AddLine(point(8.0f, 2.0f), point(8.0f, 14.0f), color, thickness);
        }
        else if(kind == static_cast<int>(AssetEditorTabKind::Material))
        {
            draw.AddCircle(point(8.0f, 8.0f), 6.0f * scale, color, 16, thickness);
            draw.AddBezierQuadratic(point(3.0f, 6.5f), point(8.0f, 9.5f), point(13.0f, 6.5f), color, thickness, 8);
        }
        else if(kind == static_cast<int>(AssetEditorTabKind::Substance))
        {
            // Substance: a few particles.
            draw.AddCircleFilled(point(5.0f, 10.0f), 2.2f * scale, color);
            draw.AddCircleFilled(point(10.5f, 5.0f), 1.8f * scale, color);
            draw.AddCircleFilled(point(11.5f, 11.5f), 1.4f * scale, color);
            draw.AddCircleFilled(point(4.5f, 4.0f), 1.0f * scale, color);
        }
        else
        {
            const ImVec2 outline[] = {point(8.0f, 1.5f), point(14.0f, 4.7f), point(14.0f, 11.3f), point(8.0f, 14.5f),
                point(2.0f, 11.3f), point(2.0f, 4.7f)};
            draw.AddPolyline(outline, 6, color, ImDrawFlags_Closed, thickness);
            draw.AddLine(point(2.0f, 4.7f), point(8.0f, 8.0f), color, thickness);
            draw.AddLine(point(14.0f, 4.7f), point(8.0f, 8.0f), color, thickness);
            draw.AddLine(point(8.0f, 8.0f), point(8.0f, 14.5f), color, thickness);
        }
    }

    std::string Ellipsize(const std::string& text, float width)
    {
        if(ImGui::CalcTextSize(text.c_str()).x <= width)
        {
            return text;
        }

        std::string label = text;

        while(!label.empty() && ImGui::CalcTextSize((label + "...").c_str()).x > width)
        {
            size_t last = label.size() - 1;

            while(last > 0 && (static_cast<unsigned char>(label[last]) & 0xc0) == 0x80)
            {
                --last;
            }

            label.resize(last);
        }

        return label + "...";
    }
}

AssetEditorTab::AssetEditorTab(AssetEditorTabKind tabKind, AssetID tabID)
    : kind(tabKind), id(std::move(tabID))
{
}
AssetEditorTab::~AssetEditorTab() = default;

float AssetEditorTabs::GetStripHeight()
{
    return ImGui::GetFrameHeight() + 4.0f + AccentHeight;
}

void AssetEditorTabs::Activate(int index)
{
    if(index < LevelTab || index >= static_cast<int>(m_tabs.size()))
    {
        return;
    }

    m_active = index;
    m_scrollToActive = index;
}

void AssetEditorTabs::Cycle(bool backwards)
{
    // LevelTab (-1) and the asset tabs form one ring.
    const int count = static_cast<int>(m_tabs.size()) + 1;
    const int position = m_active + 1;
    const int next = (position + (backwards ? count - 1 : 1)) % count;
    Activate(next - 1);
}

AssetEditorTab* AssetEditorTabs::GetActiveTab()
{
    return m_active >= 0 && m_active < static_cast<int>(m_tabs.size()) ? m_tabs[m_active].get() : nullptr;
}

int AssetEditorTabs::Find(AssetEditorTabKind kind, const std::filesystem::path& projectRoot, const AssetID& id) const
{
    for(size_t index = 0; index < m_tabs.size(); ++index)
    {
        const AssetEditorTab& tab = *m_tabs[index];

        if(tab.kind == kind && tab.id == id && tab.projectRoot == projectRoot)
        {
            return static_cast<int>(index);
        }
    }

    return -1;
}

int AssetEditorTabs::Add(std::unique_ptr<AssetEditorTab> tab)
{
    m_tabs.push_back(std::move(tab));
    return static_cast<int>(m_tabs.size()) - 1;
}

std::unique_ptr<AssetEditorTab> AssetEditorTabs::Remove(int index)
{
    if(index < 0 || index >= static_cast<int>(m_tabs.size()))
    {
        return nullptr;
    }

    std::unique_ptr<AssetEditorTab> removed = std::move(m_tabs[index]);
    m_tabs.erase(m_tabs.begin() + index);

    if(m_active == index)
    {
        m_active = index - 1;
    }
    else if(m_active > index)
    {
        --m_active;
    }

    m_scrollToActive = m_active;
    return removed;
}

AssetEditorTabs::StripActions AssetEditorTabs::DrawStrip(const EditorWorkspaceRect& rectangle,
    const std::string& levelName)
{
    StripActions actions;

    if(rectangle.size.x <= 0.0f || rectangle.size.y <= 0.0f)
    {
        return actions;
    }

    ImGui::SetNextWindowPos(rectangle.position, ImGuiCond_Always);
    ImGui::SetNextWindowSize(rectangle.size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBackground;

    if(ImGui::Begin("##AssetEditorTabStrip", nullptr, flags))
    {
        EditorWorkspace::KeepCurrentWindowBehindFloatingUI();
        ImDrawList& draw = *ImGui::GetWindowDrawList();
        const ImVec2 origin = rectangle.position;
        const ImVec2 end(origin.x + rectangle.size.x, origin.y + rectangle.size.y);
        draw.AddRectFilled(origin, end, StripBackground);
        draw.AddRectFilled(ImVec2(origin.x, end.y - AccentHeight), end, TabActive);

        const float tabHeight = rectangle.size.y - AccentHeight - 2.0f;
        const float tabTop = end.y - AccentHeight - tabHeight;
        const float iconSize = (std::min)(ImGui::GetFontSize(), tabHeight - 4.0f);
        const float closeSize = ImGui::GetFontSize();
        const float textY = tabTop + (tabHeight - ImGui::GetFontSize()) * 0.5f;

        // The hint at the right edge, while there is room for it.
        const char* hint = "Ctrl+W close \xc2\xb7 Ctrl+Tab switch";
        const float hintWidth = ImGui::CalcTextSize(hint).x;

        // Tab widths: icon, name (shrunk when the strip is crowded), the level's "(Level)" or the '*' and close mark.
        const int count = static_cast<int>(m_tabs.size()) + 1;
        std::vector<std::string> names(count);
        std::vector<float> nameWidths(count);
        std::vector<float> extras(count);
        float total = 6.0f;

        for(int position = 0; position < count; ++position)
        {
            const int index = position - 1;
            names[position] = index < 0 ? levelName : m_tabs[index]->name;
            nameWidths[position] = (std::min)(MaximumNameWidth, ImGui::CalcTextSize(names[position].c_str()).x);
            extras[position] = TabPadding * 2.0f + iconSize + 6.0f;

            if(index < 0)
            {
                extras[position] += ImGui::CalcTextSize(" (Level)").x;
            }
            else
            {
                extras[position] += ImGui::CalcTextSize("*").x + 4.0f + closeSize;
            }

            total += nameWidths[position] + extras[position] + TabGap;
        }

        const float available = rectangle.size.x - (hintWidth + 24.0f < rectangle.size.x * 0.3f ? hintWidth + 18.0f : 0.0f);

        if(total > available)
        {
            // Shrink the longest names first, down to MinimumNameWidth.
            float excess = total - available;

            while(excess > 0.5f)
            {
                const auto longest = std::max_element(nameWidths.begin(), nameWidths.end());

                if(*longest <= MinimumNameWidth)
                {
                    break;
                }

                const float step = (std::min)(excess, (std::max)(1.0f, *longest - MinimumNameWidth) * 0.25f + 1.0f);
                const float reduced = (std::max)(MinimumNameWidth, *longest - step);
                excess -= *longest - reduced;
                total -= *longest - reduced;
                *longest = reduced;
            }
        }

        // Still too wide: the strip scrolls (mouse wheel over it), keeping the active tab in view.
        const float overflow = (std::max)(0.0f, total - available);

        if(ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.0f)
        {
            m_scroll -= ImGui::GetIO().MouseWheel * 60.0f;
        }

        float x = origin.x + 6.0f;

        if(m_scrollToActive != LevelTab - 1)
        {
            float activeLeft = 6.0f;

            for(int position = 0; position < m_scrollToActive + 1; ++position)
            {
                activeLeft += nameWidths[position] + extras[position] + TabGap;
            }

            const float activeWidth = nameWidths[m_scrollToActive + 1] + extras[m_scrollToActive + 1];
            m_scroll = (std::min)(m_scroll, activeLeft - 6.0f);
            m_scroll = (std::max)(m_scroll, activeLeft + activeWidth - available);
            m_scrollToActive = LevelTab - 1;
        }

        m_scroll = std::clamp(m_scroll, 0.0f, overflow);
        x -= m_scroll;
        draw.PushClipRect(origin, ImVec2(origin.x + available, end.y), true);

        for(int position = 0; position < count; ++position)
        {
            const int index = position - 1;
            const bool active = index == m_active;
            const float width = nameWidths[position] + extras[position];
            const ImVec2 tabMinimum(x, tabTop);
            const ImVec2 tabMaximum(x + width, tabTop + tabHeight);
            x += width + TabGap;

            ImGui::PushID(position);
            ImGui::SetCursorScreenPos(tabMinimum);
            ImGui::InvisibleButton("##Tab", ImVec2(width, tabHeight),
                ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
            const bool hovered = ImGui::IsItemHovered();
            const bool leftClicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
            const bool middleClicked = ImGui::IsItemClicked(ImGuiMouseButton_Middle);

            draw.AddRectFilled(tabMinimum, tabMaximum, active ? TabActive : hovered ? TabHovered : TabBackground);
            const ImU32 text = active ? ActiveText : TabText;
            const int kind = index < 0 ? -1 : static_cast<int>(m_tabs[index]->kind);
            const ImU32 iconColor = active ? ActiveText : index < 0 ? LevelIconColor :
                kind == static_cast<int>(AssetEditorTabKind::Material) ? MaterialIconColor : MeshIconColor;
            float cursor = tabMinimum.x + TabPadding;
            DrawTabIcon(draw, ImVec2(cursor, tabTop + (tabHeight - iconSize) * 0.5f), iconSize, kind, iconColor);
            cursor += iconSize + 6.0f;
            const std::string label = Ellipsize(names[position], nameWidths[position]);
            draw.AddText(ImVec2(cursor, textY), text, label.c_str());
            cursor += nameWidths[position];

            if(index < 0)
            {
                draw.AddText(ImVec2(cursor, textY), active ? ActiveText : TabTextDim, " (Level)");
            }
            else
            {
                const AssetEditorTab& tab = *m_tabs[index];

                if(tab.unsaved)
                {
                    draw.AddText(ImVec2(cursor, textY), text, "*");
                }

                // The close mark: its own hit box inside the tab.
                const ImVec2 closeMinimum(tabMaximum.x - TabPadding - closeSize, tabTop + (tabHeight - closeSize) * 0.5f);
                const ImVec2 closeMaximum(closeMinimum.x + closeSize, closeMinimum.y + closeSize);
                const bool closeHovered = hovered && ImGui::IsMouseHoveringRect(closeMinimum, closeMaximum);

                if(closeHovered)
                {
                    draw.AddRectFilled(closeMinimum, closeMaximum, active ? IM_COL32(255, 255, 255, 50) :
                        IM_COL32(255, 255, 255, 30), 2.0f);
                }

                const float inset = closeSize * 0.3f;
                draw.AddLine(ImVec2(closeMinimum.x + inset, closeMinimum.y + inset),
                    ImVec2(closeMaximum.x - inset, closeMaximum.y - inset), text, 1.5f);
                draw.AddLine(ImVec2(closeMaximum.x - inset, closeMinimum.y + inset),
                    ImVec2(closeMinimum.x + inset, closeMaximum.y - inset), text, 1.5f);

                if((leftClicked && closeHovered) || middleClicked)
                {
                    actions.close = index;
                }

                if(hovered && !closeHovered)
                {
                    const std::string kindName = tab.kind == AssetEditorTabKind::Material ? "Material" :
                        tab.kind == AssetEditorTabKind::Substance ? "Substance" : "Mesh";
                    ImGui::SetTooltip("%s: %s%s", kindName.c_str(), tab.name.c_str(),
                        tab.unsaved ? "\nUnsaved changes" : "");
                }
            }

            if(leftClicked && !actions.close)
            {
                actions.activate = index;
            }

            ImGui::PopID();
        }

        draw.PopClipRect();

        if(available < rectangle.size.x)
        {
            draw.AddText(ImVec2(end.x - hintWidth - 8.0f, textY), TabTextDim, hint);
        }
    }

    ImGui::End();
    ImGui::PopStyleVar(3);
    return actions;
}
