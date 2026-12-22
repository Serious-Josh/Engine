#pragma once

#include "Renderer/HdrOutputMath.h"

#include <imgui.h>

#include <algorithm>

// CS10c follow-up: what the Editor's color controls need to draw a swatch with its true (wide-gamut, float) color while HDR output
// runs. The renderer fills it each frame (Renderer::ApplyDisplayOutput) and on the switch between SDR and HDR; the controls read
// it (ColorInputControls.h). ImGui's vertex colors are 8-bit sRGB, so the swatch is an ImGui draw callback (`draw`, the
// renderer's UiSwatchPass) that fills the item's rectangle with a float color in the FP16 UI target.
namespace UiWideColor
{
    struct State
    {
        // HDR output runs and the swatch pipeline exists: the controls add the callback.
        bool hdr = false;
        // The UI target is FP16 now (the callback binds the pipeline variant for the target's format).
        bool targetFp16 = false;
        HdrOutputMath::DisplayGamut gamut;
        float uiWhiteNits = 80.0f;
        ImDrawCallback draw = nullptr;
    };

    // The callback's data (copied into the draw list by ImDrawList::AddCallback): the rectangle in ImGui coordinates and the
    // color the UI target takes (extended sRGB relative to UI white).
    struct SwatchCommand
    {
        float rectangle[4] = {};
        float color[3] = {};
    };

    inline State& Current()
    {
        static State state;
        return state;
    }

    // Fills [minimum, maximum] with the float color over what ImGui drew there, then resets ImGui's render state. HDR output only.
    inline void FillRectangle(const ImVec2& minimum, const ImVec2& maximum, const float (&color)[3])
    {
        const State& state = Current();
        ImGuiPlatformIO& platform = ImGui::GetPlatformIO();

        if(!state.hdr || !state.draw || !platform.DrawCallback_ResetRenderState || maximum.x <= minimum.x || maximum.y <= minimum.y)
        {
            return;
        }

        SwatchCommand command;
        command.rectangle[0] = minimum.x;
        command.rectangle[1] = minimum.y;
        command.rectangle[2] = maximum.x;
        command.rectangle[3] = maximum.y;
        command.color[0] = color[0];
        command.color[1] = color[1];
        command.color[2] = color[2];
        ImDrawList* const drawList = ImGui::GetWindowDrawList();
        drawList->AddCallback(state.draw, &command, sizeof(command));
        drawList->AddCallback(platform.DrawCallback_ResetRenderState, nullptr);
    }

    // The last item (a color button) filled with the float color, inside its border (ImGui draws one of at least 1 pixel).
    inline void FillLastItem(const float (&color)[3])
    {
        const float border = (std::max)(ImGui::GetStyle().FrameBorderSize, 1.0f);
        const ImVec2 minimum = ImGui::GetItemRectMin();
        const ImVec2 maximum = ImGui::GetItemRectMax();
        FillRectangle(ImVec2(minimum.x + border, minimum.y + border), ImVec2(maximum.x - border, maximum.y - border), color);
    }
}
