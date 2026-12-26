#include "Editor/UVTransformControls.h"
#include "Editor/InspectorLayout.h"

#include "Editor/InspectorNumericDrag.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <string>

namespace
{
    // The reset arrow the material Details panel draws (MaterialDetailsPanel.cpp), so the two editors match.
    void DrawResetArrow(ImDrawList& draw, ImVec2 minimum, float size, ImU32 color)
    {
        const ImVec2 center(minimum.x + size * 0.5f, minimum.y + size * 0.5f);
        const float radius = size * 0.28f;
        constexpr float start = 3.14159265f * -0.15f;
        constexpr float end = 3.14159265f * 1.45f;
        draw.PathArcTo(center, radius, start, end, 12);
        draw.PathStroke(color, 0, 1.5f);
        const ImVec2 tip(center.x + std::cos(start) * radius, center.y + std::sin(start) * radius);
        const float head = size * 0.18f;
        draw.AddTriangleFilled(ImVec2(tip.x - head, tip.y - head * 0.2f), ImVec2(tip.x + head, tip.y - head * 0.2f),
            ImVec2(tip.x, tip.y + head * 1.1f), color);
    }

    constexpr InspectorDragSpec TilingDrag{0.01f, SurfaceUV::MinimumTiling, 1000.0f, false, "%.4g"};
    constexpr InspectorDragSpec OffsetDrag{0.01f, 0.0f, 0.0f, false, "%.4g"};
}

UVTransformControlResult DrawUVTransformControls(const char* id, UVTransform& draft, bool canReset, const char* inherited,
    float labelWidth)
{
    UVTransformControlResult result = UVTransformControlResult::Idle;
    ImGui::PushID(id);
    const float arrow = ImGui::GetFrameHeight();

    const auto row = [&](const char* label, float* values, const InspectorDragSpec& spec, const char* tooltip)
    {
        ImGui::AlignTextToFramePadding();
        InspectorLayout::TextUnformatted(label);
        ImGui::SameLine(labelWidth);
        ImGui::SetNextItemWidth((std::max)(60.0f, ImGui::GetContentRegionAvail().x - arrow - ImGui::GetStyle().ItemSpacing.x));
        const InspectorDragResult drag = InspectorDragFloats((std::string("##") + label).c_str(), values, 2, spec);
        ImGui::SetItemTooltip("%s", tooltip);

        if(drag == InspectorDragResult::Editing && result == UVTransformControlResult::Idle)
        {
            result = UVTransformControlResult::Editing;
        }
        else if(drag == InspectorDragResult::Committed)
        {
            result = UVTransformControlResult::Committed;
        }
    };

    row("Tiling", draft.tiling.data(), TilingDrag, "How many times the slot's textures repeat across the mesh's UV range "
        "(U, V). Every texture of the slot's material, in every render path.");

    for(float& tiling : draft.tiling)
    {
        // Positive only (0 collapses every texel to one point; mirroring is not supported).
        if(!(tiling >= SurfaceUV::MinimumTiling))
        {
            tiling = SurfaceUV::MinimumTiling;
        }
    }

    if(canReset)
    {
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - arrow);
        const bool clicked = ImGui::InvisibleButton("##ResetUV", ImVec2(arrow, arrow));
        const ImU32 color = ImGui::IsItemHovered() ? IM_COL32(169, 205, 245, 255) : IM_COL32(127, 182, 240, 255);
        DrawResetArrow(*ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), arrow, color);
        ImGui::SetItemTooltip("Reset to %s", inherited);

        if(clicked)
        {
            result = UVTransformControlResult::Reset;
        }
    }

    row("Offset", draft.offset.data(), OffsetDrag, "Shifts the slot's textures across the surface, in texture repeats (U, V).");

    for(float& offset : draft.offset)
    {
        if(!std::isfinite(offset))
        {
            offset = 0.0f;
        }
    }

    ImGui::PopID();
    return result;
}
