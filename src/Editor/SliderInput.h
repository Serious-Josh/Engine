#pragma once

#include <imgui.h>
#include <imgui_internal.h>

#include <cstddef>
#include <cstring>
#include <unordered_map>
#include "Editor/InspectorLayout.h"

// Editor sliders: ImGui's SliderFloat / SliderInt / SliderScalar with the same signatures, plus double-click to type a value
// (Ctrl+click still works). ImGui sliders take a value on the first click, so a double-click first puts back the value from
// before the gesture's first click, then opens the text field. The slider stays the last item, so callers' IsItemActive,
// IsItemDeactivatedAfterEdit and tooltips keep working.
namespace SliderInput
{
    namespace Detail
    {
        struct Stash
        {
            unsigned char bytes[8] = {};
            double time = 0.0;
        };

        inline std::unordered_map<ImGuiID, Stash>& Stashes()
        {
            static std::unordered_map<ImGuiID, Stash> stashes;
            return stashes;
        }

        template<typename Call>
        bool WithTyping(void* data, std::size_t size, Call&& call)
        {
            unsigned char before[8] = {};
            std::memcpy(before, data, size);
            bool changed = call();

            ImGuiContext& g = *GImGui;
            const ImGuiID id = g.LastItemData.ID;

            if(id == 0 || ImGui::TempInputIsActive(id))
            {
                return changed;
            }

            std::unordered_map<ImGuiID, Stash>& stashes = Stashes();

            // The value before the gesture: kept from the first click while a second one may still come.
            if(ImGui::IsItemActivated())
            {
                const auto found = stashes.find(id);

                if(found == stashes.end() || g.Time - found->second.time > double(g.IO.MouseDoubleClickTime))
                {
                    if(stashes.size() > 64)
                    {
                        stashes.clear();
                    }

                    Stash stash;
                    std::memcpy(stash.bytes, before, size);
                    stash.time = g.Time;
                    stashes[id] = stash;
                }
            }

            if(ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && (ImGui::IsItemActive() || ImGui::IsItemHovered()))
            {
                if(const auto found = stashes.find(id); found != stashes.end())
                {
                    if(std::memcmp(data, found->second.bytes, size) != 0)
                    {
                        std::memcpy(data, found->second.bytes, size);
                        changed = true;
                    }

                    stashes.erase(found);
                }

                // Next frame the slider opens its text field (as Enter on a focused slider does).
                if(g.ActiveId == id)
                {
                    ImGui::ClearActiveID();
                }

                g.NavNextActivateId = id;
                g.NavNextActivateFlags = ImGuiActivateFlags_PreferInput;
            }

            return changed;
        }
    }

    inline bool SliderFloat(const char* label, float* v, float v_min, float v_max, const char* format = "%.3f",
        ImGuiSliderFlags flags = 0)
    {
        return Detail::WithTyping(v, sizeof(float), [&]() { return InspectorLayout::SliderFloat(label, v, v_min, v_max, format, flags); });
    }

    inline bool SliderInt(const char* label, int* v, int v_min, int v_max, const char* format = "%d", ImGuiSliderFlags flags = 0)
    {
        return Detail::WithTyping(v, sizeof(int), [&]() { return InspectorLayout::SliderInt(label, v, v_min, v_max, format, flags); });
    }

    inline bool SliderScalar(const char* label, ImGuiDataType data_type, void* p_data, const void* p_min, const void* p_max,
        const char* format = nullptr, ImGuiSliderFlags flags = 0)
    {
        const std::size_t size = ImGui::DataTypeGetInfo(data_type)->Size;
        return Detail::WithTyping(p_data, size, [&]()
            { return InspectorLayout::SliderScalar(label, data_type, p_data, p_min, p_max, format, flags); });
    }
}
