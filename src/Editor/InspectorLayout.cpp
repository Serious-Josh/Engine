#include "Editor/InspectorLayout.h"

#include "imgui_internal.h"

#include <algorithm>
#include <cfloat>
#include <cstdarg>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    // Root windows with an open Scope (innermost last).
    std::vector<ImGuiWindow*>& Roots()
    {
        static std::vector<ImGuiWindow*> roots;
        return roots;
    }

    float s_nextTrailing = 0.0f;
}

namespace InspectorLayout
{
    Scope::Scope()
    {
        ImGuiContext* context = ImGui::GetCurrentContext();

        if(context && context->CurrentWindow)
        {
            Roots().push_back(context->CurrentWindow->RootWindow);
            m_pushed = true;
        }
    }

    Scope::~Scope()
    {
        if(m_pushed && !Roots().empty())
        {
            Roots().pop_back();
        }
    }

    bool Active()
    {
        ImGuiContext* context = ImGui::GetCurrentContext();

        if(!context || Roots().empty())
        {
            return false;
        }

        ImGuiWindow* window = context->CurrentWindow;

        // Popups, menus and tooltips are root windows of their own, so they match only a Scope opened inside them; auto-sizing
        // windows would chase their own width.
        if(!window || window->SkipItems || window->RootWindow != Roots().back() ||
            (window->Flags & (ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_AlwaysAutoResize)) != 0)
        {
            return false;
        }

        // Cells keep their own layout, and a widget after SameLine is part of the caller's own row.
        return context->CurrentTable == nullptr && window->DC.CurrentColumns == nullptr && !window->DC.IsSameLine;
    }

    float LabelColumnWidth(float contentWidth)
    {
        return std::clamp(contentWidth * 0.36f, 70.0f, 170.0f);
    }

    void DrawLabel(const char* label, ImVec2 position, float width)
    {
        const char* end = ImGui::FindRenderedTextEnd(label);
        const ImGuiStyle& style = ImGui::GetStyle();
        const float clipRight = position.x + width - style.ItemSpacing.x;
        const float height = ImGui::GetFrameHeight();
        ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), ImVec2(position.x, position.y + style.FramePadding.y),
            ImVec2(clipRight, position.y + height), clipRight, label, end, nullptr);

        // The whole label on hover when it did not fit.
        if(ImGui::CalcTextSize(label, end).x > width - style.ItemSpacing.x &&
            ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
            ImGui::IsMouseHoveringRect(position, ImVec2(position.x + width, position.y + height)))
        {
            ImGui::SetTooltip("%.*s", static_cast<int>(end - label), label);
        }
    }

    void SetNextTrailing(float width)
    {
        s_nextTrailing = (std::max)(0.0f, width);
    }

    Row::Row(const char* label, ValueShape shape)
    {
        const float trailing = s_nextTrailing;
        s_nextTrailing = 0.0f;

        if(!label || ImGui::FindRenderedTextEnd(label) == label || !Active())
        {
            return;
        }

        ImGuiContext& g = *GImGui;
        ImGuiWindow* window = g.CurrentWindow;
        const ImGuiStyle& style = g.Style;
        const float lineStart = window->DC.CursorPos.x;
        const float y = window->DC.CursorPos.y;
        const float right = lineStart + ImGui::GetContentRegionAvail().x;
        const float contentLeft = window->WorkRect.Min.x;

        // The column edge follows the window (not the indent), so values line up in indented rows too.
        const float columnRight = (std::max)(contentLeft + LabelColumnWidth(right - contentLeft), lineStart + 40.0f);
        DrawLabel(label, ImVec2(lineStart, y), columnRight - lineStart);

        // A negative width from the caller keeps its ImGui meaning: that much room is left at the right.
        float reserve = trailing;

        if((g.NextItemData.HasFlags & ImGuiNextItemDataFlags_HasWidth) != 0 && g.NextItemData.Width < 0.0f)
        {
            reserve = (std::max)(reserve, -g.NextItemData.Width);
        }

        const float width = (std::max)(40.0f, right - columnRight - reserve);
        ImGui::SetCursorScreenPos(ImVec2(columnRight, y));
        ImGui::SetNextItemWidth(width);

        m_window = window;
        m_right = shape == ValueShape::Square ? columnRight + ImGui::GetFrameHeight() : columnRight + width;
        m_maxX = window->DC.CursorMaxPos.x;
        m_idealMaxX = window->DC.IdealMaxPos.x;

        // ImGui draws the label after the value; the clip hides it (and keeps its area from taking hover or clicks).
        const float clipRight = m_right + (std::min)(2.0f, style.ItemInnerSpacing.x * 0.5f);
        window->DrawList->PushClipRect(ImVec2(window->ClipRect.Min.x, window->ClipRect.Min.y),
            ImVec2(clipRight, window->ClipRect.Max.y), true);
        window->ClipRect = window->DrawList->_ClipRectStack.back();
    }

    Row::~Row()
    {
        if(!m_window)
        {
            return;
        }

        // The widget may have opened a popup (BeginCombo): the clip belongs to the row's window.
        m_window->DrawList->PopClipRect();
        m_window->ClipRect = m_window->DrawList->_ClipRectStack.back();

        m_window->DC.CursorMaxPos.x = (std::max)(m_maxX, (std::min)(m_window->DC.CursorMaxPos.x, m_right));
        m_window->DC.IdealMaxPos.x = (std::max)(m_idealMaxX, (std::min)(m_window->DC.IdealMaxPos.x, m_right));
        m_window->DC.CursorPosPrevLine.x = (std::min)(m_window->DC.CursorPosPrevLine.x, m_right);

        ImGuiContext& g = *GImGui;

        if(g.CurrentWindow == m_window)
        {
            g.LastItemData.Rect.Max.x = (std::min)(g.LastItemData.Rect.Max.x, m_right);
            g.LastItemData.NavRect.Max.x = (std::min)(g.LastItemData.NavRect.Max.x, m_right);
        }
    }

    bool Checkbox(const char* label, bool* v)
    {
        Row row(label, ValueShape::Square);
        return ImGui::Checkbox(label, v);
    }

    namespace
    {
        // The preview cut to the combo's text area with "...", or the preview itself when it fits.
        std::string FittedPreview(const char* preview, ImGuiComboFlags flags, bool& cut)
        {
            cut = false;

            if(!preview || !TextActive() || (flags & ImGuiComboFlags_NoPreview) != 0)
            {
                return preview ? std::string(preview) : std::string();
            }

            const ImGuiStyle& style = ImGui::GetStyle();
            const float arrow = (flags & ImGuiComboFlags_NoArrowButton) != 0 ? 0.0f : ImGui::GetFrameHeight();
            const float room = ImGui::CalcItemWidth() - arrow - style.FramePadding.x * 2.0f;
            std::string text(preview, ImGui::FindRenderedTextEnd(preview));

            if(ImGui::CalcTextSize(text.c_str()).x <= room)
            {
                return std::string(preview);
            }

            cut = true;

            while(!text.empty() && ImGui::CalcTextSize((text + "...").c_str()).x > room)
            {
                // Remove a complete UTF-8 code point.
                size_t last = text.size() - 1;

                while(last > 0 && (static_cast<unsigned char>(text[last]) & 0xc0) == 0x80)
                {
                    --last;
                }

                text.resize(last);
            }

            return text + "...";
        }

        const char* ArrayItem(void* data, int index)
        {
            return static_cast<const char* const*>(data)[index];
        }

        const char* ZeroSeparatedItem(void* data, int index)
        {
            const char* item = static_cast<const char*>(data);

            while(index-- > 0 && *item)
            {
                item += std::strlen(item) + 1;
            }

            return *item ? item : "";
        }

        int ZeroSeparatedCount(const char* items)
        {
            int count = 0;

            for(const char* item = items; *item; item += std::strlen(item) + 1)
            {
                ++count;
            }

            return count;
        }
    }

    bool BeginCombo(const char* label, const char* preview_value, ImGuiComboFlags flags)
    {
        ImGuiWindow* window = GImGui->CurrentWindow;
        bool cut = false;
        bool open = false;

        {
            Row row(label, (flags & ImGuiComboFlags_NoPreview) != 0 ? ValueShape::Square : ValueShape::Fill);
            const std::string preview = FittedPreview(preview_value, flags, cut);
            open = ImGui::BeginCombo(label, preview_value ? preview.c_str() : nullptr, flags);
        }

        // The whole value on hover when it was cut (the popup shows it too once open).
        if(cut && !open && GImGui->CurrentWindow == window && ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s", preview_value);
        }

        return open;
    }

    // ImGui::Combo's own steps (same IDs), with the preview going through BeginCombo above.
    bool Combo(const char* label, int* current_item, const char* (*getter)(void* user_data, int idx), void* user_data,
        int items_count, int popup_max_height_in_items)
    {
        ImGuiContext& g = *GImGui;
        const char* preview_value = nullptr;

        if(((g.NextItemData.ItemFlagsSet | g.CurrentItemFlags) & ImGuiItemFlags_MixedValue) != 0)
        {
            preview_value = "";
        }
        else if(*current_item >= 0 && *current_item < items_count)
        {
            preview_value = getter(user_data, *current_item);
        }

        if(popup_max_height_in_items != -1 && (g.NextWindowData.HasFlags & ImGuiNextWindowDataFlags_HasSizeConstraint) == 0)
        {
            ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f),
                ImVec2(FLT_MAX, (g.FontSize + g.Style.ItemSpacing.y) * popup_max_height_in_items - g.Style.ItemSpacing.y +
                g.Style.WindowPadding.y * 2.0f));
        }

        if(!BeginCombo(label, preview_value, ImGuiComboFlags_None))
        {
            return false;
        }

        bool changed = false;
        ImGuiListClipper clipper;
        clipper.Begin(items_count);
        clipper.IncludeItemByIndex(*current_item);

        while(clipper.Step())
        {
            for(int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index)
            {
                const char* text = getter(user_data, index);
                ImGui::PushID(index);
                const bool selected = index == *current_item;

                if(ImGui::Selectable(text ? text : "*Unknown item*", selected) && *current_item != index)
                {
                    changed = true;
                    *current_item = index;
                }

                if(selected)
                {
                    ImGui::SetItemDefaultFocus();
                }

                ImGui::PopID();
            }
        }

        ImGui::EndCombo();

        if(changed)
        {
            ImGui::MarkItemEdited(g.LastItemData.ID);
        }

        return changed;
    }

    bool Combo(const char* label, int* current_item, const char* const items[], int items_count, int popup_max_height_in_items)
    {
        return Combo(label, current_item, &ArrayItem, const_cast<void*>(static_cast<const void*>(items)), items_count,
            popup_max_height_in_items);
    }

    bool Combo(const char* label, int* current_item, const char* items_separated_by_zeros, int popup_max_height_in_items)
    {
        return Combo(label, current_item, &ZeroSeparatedItem, const_cast<char*>(items_separated_by_zeros),
            ZeroSeparatedCount(items_separated_by_zeros), popup_max_height_in_items);
    }

    bool DragFloat(const char* label, float* v, float v_speed, float v_min, float v_max, const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::DragFloat(label, v, v_speed, v_min, v_max, format, flags);
    }

    bool DragFloat2(const char* label, float v[2], float v_speed, float v_min, float v_max, const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::DragFloat2(label, v, v_speed, v_min, v_max, format, flags);
    }

    bool DragFloat3(const char* label, float v[3], float v_speed, float v_min, float v_max, const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::DragFloat3(label, v, v_speed, v_min, v_max, format, flags);
    }

    bool DragFloat4(const char* label, float v[4], float v_speed, float v_min, float v_max, const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::DragFloat4(label, v, v_speed, v_min, v_max, format, flags);
    }

    bool DragFloatRange2(const char* label, float* v_current_min, float* v_current_max, float v_speed, float v_min, float v_max,
        const char* format, const char* format_max, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::DragFloatRange2(label, v_current_min, v_current_max, v_speed, v_min, v_max, format, format_max, flags);
    }

    bool DragInt(const char* label, int* v, float v_speed, int v_min, int v_max, const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::DragInt(label, v, v_speed, v_min, v_max, format, flags);
    }

    bool DragScalar(const char* label, ImGuiDataType data_type, void* p_data, float v_speed, const void* p_min, const void* p_max,
        const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::DragScalar(label, data_type, p_data, v_speed, p_min, p_max, format, flags);
    }

    bool DragScalarN(const char* label, ImGuiDataType data_type, void* p_data, int components, float v_speed, const void* p_min,
        const void* p_max, const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::DragScalarN(label, data_type, p_data, components, v_speed, p_min, p_max, format, flags);
    }

    bool SliderFloat(const char* label, float* v, float v_min, float v_max, const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::SliderFloat(label, v, v_min, v_max, format, flags);
    }

    bool SliderFloat3(const char* label, float v[3], float v_min, float v_max, const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::SliderFloat3(label, v, v_min, v_max, format, flags);
    }

    bool SliderInt(const char* label, int* v, int v_min, int v_max, const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::SliderInt(label, v, v_min, v_max, format, flags);
    }

    bool SliderScalar(const char* label, ImGuiDataType data_type, void* p_data, const void* p_min, const void* p_max,
        const char* format, ImGuiSliderFlags flags)
    {
        Row row(label);
        return ImGui::SliderScalar(label, data_type, p_data, p_min, p_max, format, flags);
    }

    bool InputText(const char* label, char* buf, size_t buf_size, ImGuiInputTextFlags flags, ImGuiInputTextCallback callback,
        void* user_data)
    {
        Row row(label);
        return ImGui::InputText(label, buf, buf_size, flags, callback, user_data);
    }

    bool InputTextWithHint(const char* label, const char* hint, char* buf, size_t buf_size, ImGuiInputTextFlags flags,
        ImGuiInputTextCallback callback, void* user_data)
    {
        Row row(label);
        return ImGui::InputTextWithHint(label, hint, buf, buf_size, flags, callback, user_data);
    }

    bool InputFloat(const char* label, float* v, float step, float step_fast, const char* format, ImGuiInputTextFlags flags)
    {
        Row row(label);
        return ImGui::InputFloat(label, v, step, step_fast, format, flags);
    }

    bool InputFloat3(const char* label, float v[3], const char* format, ImGuiInputTextFlags flags)
    {
        Row row(label);
        return ImGui::InputFloat3(label, v, format, flags);
    }

    bool InputInt(const char* label, int* v, int step, int step_fast, ImGuiInputTextFlags flags)
    {
        Row row(label);
        return ImGui::InputInt(label, v, step, step_fast, flags);
    }

    bool InputScalar(const char* label, ImGuiDataType data_type, void* p_data, const void* p_step, const void* p_step_fast,
        const char* format, ImGuiInputTextFlags flags)
    {
        Row row(label);
        return ImGui::InputScalar(label, data_type, p_data, p_step, p_step_fast, format, flags);
    }

    bool ColorEdit3(const char* label, float col[3], ImGuiColorEditFlags flags)
    {
        Row row(label, (flags & ImGuiColorEditFlags_NoInputs) != 0 ? ValueShape::Square : ValueShape::Fill);
        return ImGui::ColorEdit3(label, col, flags);
    }

    bool ColorEdit4(const char* label, float col[4], ImGuiColorEditFlags flags)
    {
        Row row(label, (flags & ImGuiColorEditFlags_NoInputs) != 0 ? ValueShape::Square : ValueShape::Fill);
        return ImGui::ColorEdit4(label, col, flags);
    }
    bool TextActive()
    {
        ImGuiContext* context = ImGui::GetCurrentContext();

        if(!context || Roots().empty())
        {
            return false;
        }

        ImGuiWindow* window = context->CurrentWindow;
        return window && !window->SkipItems && window->RootWindow == Roots().back() &&
            (window->Flags & ImGuiWindowFlags_Tooltip) == 0;
    }

    namespace
    {
        void ClippedText(const char* text, const char* end)
        {
            if(!end)
            {
                end = text + std::strlen(text);
            }

            if(!TextActive())
            {
                ImGui::TextUnformatted(text, end);
                return;
            }

            // Several lines (a status with details): wrapped at the panel edge, which also stays on screen.
            if(std::memchr(text, '\n', static_cast<size_t>(end - text)) != nullptr)
            {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(text, end);
                ImGui::PopTextWrapPos();
                return;
            }

            const ImVec2 size = ImGui::CalcTextSize(text, end);
            const float available = ImGui::GetContentRegionAvail().x;

            if(size.x <= available)
            {
                ImGui::TextUnformatted(text, end);
                return;
            }

            ImGuiWindow* window = GImGui->CurrentWindow;
            const float width = (std::max)(available, ImGui::GetFontSize());
            const ImVec2 position(window->DC.CursorPos.x, window->DC.CursorPos.y + window->DC.CurrLineTextBaseOffset);
            const ImRect bounds(position, ImVec2(position.x + width, position.y + size.y));
            ImGui::ItemSize(ImVec2(width, size.y), 0.0f);

            if(!ImGui::ItemAdd(bounds, 0))
            {
                return;
            }

            ImGui::RenderTextEllipsis(window->DrawList, bounds.Min, bounds.Max, bounds.Max.x, text, end, &size);

            if(ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%.*s", static_cast<int>(end - text), text);
            }
        }

        void ClippedTextV(const char* fmt, va_list args)
        {
            const char* text = nullptr;
            const char* end = nullptr;
            ImFormatStringToTempBufferV(&text, &end, fmt, args);
            ClippedText(text, end);
        }

        // The label of a button or header drawn with transparent text, put back with "..." inside [left, right].
        void EllipsisOverItem(const char* label, const char* end, ImVec2 position, float right, const ImVec2& labelSize)
        {
            ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), position, ImVec2(right, position.y + labelSize.y), right,
                label, end, &labelSize);

            if(ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%.*s", static_cast<int>(end - label), label);
            }
        }

        template<typename Call>
        bool ClippedButton(const char* label, ImVec2 size, ImVec2 padding, Call&& call)
        {
            if(!TextActive())
            {
                return call(size);
            }

            const char* end = ImGui::FindRenderedTextEnd(label);
            const ImVec2 labelSize = ImGui::CalcTextSize(label, end);
            const float available = ImGui::GetContentRegionAvail().x;
            float width = size.x > 0.0f ? size.x : size.x < 0.0f ? available + size.x : labelSize.x + padding.x * 2.0f;

            if(width <= available && labelSize.x <= width - padding.x * 2.0f)
            {
                return call(size);
            }

            width = (std::min)(width, (std::max)(available, ImGui::GetFrameHeight()));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            const bool pressed = call(ImVec2(width, size.y));
            ImGui::PopStyleColor();
            const ImVec2 minimum = ImGui::GetItemRectMin();
            const ImVec2 maximum = ImGui::GetItemRectMax();
            const float y = minimum.y + (maximum.y - minimum.y - labelSize.y) * 0.5f;
            EllipsisOverItem(label, end, ImVec2(minimum.x + padding.x, y), maximum.x - padding.x, labelSize);
            return pressed;
        }

        template<typename Call>
        bool ClippedHeader(const char* label, ImGuiTreeNodeFlags flags, Call&& call)
        {
            constexpr ImGuiTreeNodeFlags plain = ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_Bullet |
                ImGuiTreeNodeFlags_UpsideDownArrow | ImGuiTreeNodeFlags_SpanAllColumns;

            if(!TextActive() || (flags & plain) != 0 || GImGui->CurrentTable != nullptr)
            {
                return call();
            }

            ImGuiContext& g = *GImGui;
            ImGuiWindow* window = g.CurrentWindow;
            const ImGuiStyle& style = g.Style;
            const char* end = ImGui::FindRenderedTextEnd(label);
            const ImVec2 labelSize = ImGui::CalcTextSize(label, end);
            const bool framed = (flags & ImGuiTreeNodeFlags_Framed) != 0;
            const bool framePadding = framed || (flags & ImGuiTreeNodeFlags_FramePadding) != 0;
            const ImVec2 padding = framePadding ? style.FramePadding :
                ImVec2(style.FramePadding.x, (std::min)(window->DC.CurrLineTextBaseOffset, style.FramePadding.y));
            const float offsetX = g.FontSize + (framed ? padding.x * 3.0f : padding.x * 2.0f);
            const float offsetY = framePadding ? (std::max)(style.FramePadding.y, window->DC.CurrLineTextBaseOffset) :
                window->DC.CurrLineTextBaseOffset;
            const ImVec2 textPosition(window->DC.CursorPos.x + offsetX, window->DC.CursorPos.y + offsetY);
            const float right = window->WorkRect.Max.x;

            if(labelSize.x <= right - textPosition.x)
            {
                return call();
            }

            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            const bool open = call();
            ImGui::PopStyleColor();

            if(!ImGui::IsItemVisible())
            {
                return open;
            }

            // The arrow used the transparent text color too: draw it again where ImGui draws it.
            const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
            const ImGuiDir direction = open ? ImGuiDir_Down : ImGuiDir_Right;
            const float arrowX = textPosition.x - offsetX + padding.x;

            if(framed)
            {
                ImGui::RenderArrow(window->DrawList, ImVec2(arrowX, textPosition.y), color, direction, 1.0f);
            }
            else
            {
                ImGui::RenderArrow(window->DrawList, ImVec2(arrowX, textPosition.y + g.FontSize * 0.15f), color, direction, 0.70f);
            }

            EllipsisOverItem(label, end, textPosition, right, labelSize);
            return open;
        }
    }

    void TextUnformatted(const char* text, const char* text_end)
    {
        ClippedText(text, text_end);
    }

    void Text(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        ClippedTextV(fmt, args);
        va_end(args);
    }

    void TextLine(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);

        if(TextActive())
        {
            ClippedTextV(fmt, args);
        }
        else
        {
            const bool wrap = GImGui->CurrentWindow->DC.TextWrapPos < 0.0f;

            if(wrap)
            {
                ImGui::PushTextWrapPos(0.0f);
            }

            ImGui::TextV(fmt, args);

            if(wrap)
            {
                ImGui::PopTextWrapPos();
            }
        }

        va_end(args);
    }

    void TextDisabled(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        ImGui::PushStyleColor(ImGuiCol_Text, GImGui->Style.Colors[ImGuiCol_TextDisabled]);
        ClippedTextV(fmt, args);
        ImGui::PopStyleColor();
        va_end(args);
    }

    void TextColored(const ImVec4& col, const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        ImGui::PushStyleColor(ImGuiCol_Text, col);
        ClippedTextV(fmt, args);
        ImGui::PopStyleColor();
        va_end(args);
    }

    bool Button(const char* label, const ImVec2& size)
    {
        return ClippedButton(label, size, ImGui::GetStyle().FramePadding, [label](ImVec2 used)
        {
            return ImGui::Button(label, used);
        });
    }

    bool SmallButton(const char* label)
    {
        return ClippedButton(label, ImVec2(0.0f, 0.0f), ImVec2(ImGui::GetStyle().FramePadding.x, 0.0f), [label](ImVec2 used)
        {
            if(used.x <= 0.0f)
            {
                return ImGui::SmallButton(label);
            }

            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, 0.0f));
            const bool pressed = ImGui::ButtonEx(label, ImVec2(used.x, 0.0f), ImGuiButtonFlags_AlignTextBaseLine);
            ImGui::PopStyleVar();
            return pressed;
        });
    }

    bool CollapsingHeader(const char* label, ImGuiTreeNodeFlags flags)
    {
        return ClippedHeader(label, flags | ImGuiTreeNodeFlags_CollapsingHeader, [&]()
        {
            return ImGui::CollapsingHeader(label, flags);
        });
    }

    bool CollapsingHeader(const char* label, bool* p_visible, ImGuiTreeNodeFlags flags)
    {
        // With a close button ImGui already clips the label before the button, inside the frame.
        return ImGui::CollapsingHeader(label, p_visible, flags);
    }

    bool TreeNode(const char* label)
    {
        return ClippedHeader(label, 0, [&]()
        {
            return ImGui::TreeNode(label);
        });
    }

    bool TreeNodeEx(const char* label, ImGuiTreeNodeFlags flags)
    {
        return ClippedHeader(label, flags, [&]()
        {
            return ImGui::TreeNodeEx(label, flags);
        });
    }

    namespace
    {
        std::string FormatV(const char* fmt, va_list args)
        {
            const char* text = nullptr;
            const char* end = nullptr;
            ImFormatStringToTempBufferV(&text, &end, fmt, args);
            return std::string(text, end);
        }

        // The displayed text is copied: ImGui formats into the same temporary buffer.
        template<typename Id>
        bool FormattedNode(Id id, ImGuiTreeNodeFlags flags, const std::string& text)
        {
            return ClippedHeader(text.c_str(), flags, [&]()
            {
                return ImGui::TreeNodeEx(id, flags, "%s", text.c_str());
            });
        }
    }

    bool TreeNode(const char* str_id, const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        const std::string text = FormatV(fmt, args);
        va_end(args);
        return FormattedNode(str_id, 0, text);
    }

    bool TreeNode(const void* ptr_id, const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        const std::string text = FormatV(fmt, args);
        va_end(args);
        return FormattedNode(ptr_id, 0, text);
    }

    bool TreeNodeEx(const char* str_id, ImGuiTreeNodeFlags flags, const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        const std::string text = FormatV(fmt, args);
        va_end(args);
        return FormattedNode(str_id, flags, text);
    }

    bool TreeNodeEx(const void* ptr_id, ImGuiTreeNodeFlags flags, const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        const std::string text = FormatV(fmt, args);
        va_end(args);
        return FormattedNode(ptr_id, flags, text);
    }
}
