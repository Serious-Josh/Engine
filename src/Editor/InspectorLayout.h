#pragma once

#include <imgui.h>

#include <cstddef>
#include <utility>

struct ImGuiWindow;

// InspectorLayout: the Engine's standard property panel (2026-12-25). Every Inspector-style panel (the Inspector, the
// material, mesh and substance tabs, Project Settings, Build Game, Rendering Settings) uses it, and any new property panel
// should too. It is the Material Details layout:
//   - each row has its label in a left column, 36% of the content width clamped to 70-170 px; a longer label ends in "..."
//     and shows in full on hover;
//   - the value widget (dropdown, field, slider, drag, color, checkbox) fills the rest of the row, so it grows and shrinks
//     with the panel; multi-component values split that width evenly; checkboxes sit at the start of the value column;
//   - text never leaves the panel: one-line text, button text, header labels and combo previews that do not fit end in
//     "..." and show in full on hover; multi-line text wraps.
//
// Usage: open a Scope right after Begin (or at the top of a panel's Draw), then call the wrappers below instead of ImGui's.
// They take ImGui's signatures and the same label, so widget IDs, ini state and test lookups by label are unchanged:
//
//     if(ImGui::Begin("My Panel"))
//     {
//         InspectorLayout::Scope rows;
//         InspectorLayout::DragFloat("Intensity", &intensity, 0.01f);   // label left, drag fills the row
//         InspectorLayout::Checkbox("Cast Shadows", &castShadows);
//         InspectorLayout::SetNextTrailing(buttonWidth);                // room for a button after the value
//         InspectorLayout::InputText("Path", path, sizeof(path));
//         ImGui::SameLine();
//         InspectorLayout::Button("...", ImVec2(buttonWidth, 0.0f));
//         InspectorLayout::Text("Source: %s", source.c_str());          // "..." when too long
//     }
//     ImGui::End();
//
// For a value made of several items (a field plus a picker button), lay the row out yourself with Row(label) and draw the
// items with "##" labels inside its scope. Outside a Scope, in tooltips, auto-sizing windows, tables, legacy columns or
// after SameLine the wrappers call ImGui as before; a label whose visible part is empty ("##id") is passed straight through
// (the caller laid that row out itself, as Material Details' PropertyRows does with LabelColumnWidth and DrawLabel).
// See Documentation/Editor/InspectorLayout.md.
namespace InspectorLayout
{
    // Rows apply to the current window (and its child windows) while the scope lives.
    class Scope
    {
    public:
        Scope();
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        bool m_pushed = false;
    };

    // True when a labeled widget drawn now gets a row.
    bool Active();

    // The label column's width for a content width (Material Details' rule).
    float LabelColumnWidth(float contentWidth);

    // Draws the visible part of label at position, clipped to width with "...", and shows the whole label on hover when it
    // does not fit. Submits no item, so NextItemData (widths, open state) set by the caller is kept.
    void DrawLabel(const char* label, ImVec2 position, float width);

    // Leaves width pixels at the right of the next row's value for items the caller puts after it with SameLine.
    void SetNextTrailing(float width);

    enum class ValueShape
    {
        Fill,
        Square
    };

    // Lays out one row for label: draws the label column, moves to the value column and sets the value's width. The widget
    // that follows is drawn with its full label; the row clips ImGui's own right-hand label away and puts the item's rect,
    // the next SameLine position and the content size back to the value's right edge when it ends.
    class Row
    {
    public:
        explicit Row(const char* label, ValueShape shape = ValueShape::Fill);
        ~Row();
        Row(const Row&) = delete;
        Row& operator=(const Row&) = delete;

        bool Laid() const noexcept
        {
            return m_window != nullptr;
        }

    private:
        ImGuiWindow* m_window = nullptr;
        float m_right = 0.0f;
        float m_maxX = 0.0f;
        float m_idealMaxX = 0.0f;
    };

    template<typename Draw>
    auto Labeled(const char* label, ValueShape shape, Draw&& draw)
    {
        Row row(label, shape);
        return std::forward<Draw>(draw)();
    }

    bool Checkbox(const char* label, bool* v);
    bool BeginCombo(const char* label, const char* preview_value, ImGuiComboFlags flags = 0);
    bool Combo(const char* label, int* current_item, const char* const items[], int items_count, int popup_max_height_in_items = -1);
    bool Combo(const char* label, int* current_item, const char* items_separated_by_zeros, int popup_max_height_in_items = -1);
    bool Combo(const char* label, int* current_item, const char* (*getter)(void* user_data, int idx), void* user_data,
        int items_count, int popup_max_height_in_items = -1);
    bool DragFloat(const char* label, float* v, float v_speed = 1.0f, float v_min = 0.0f, float v_max = 0.0f,
        const char* format = "%.3f", ImGuiSliderFlags flags = 0);
    bool DragFloat2(const char* label, float v[2], float v_speed = 1.0f, float v_min = 0.0f, float v_max = 0.0f,
        const char* format = "%.3f", ImGuiSliderFlags flags = 0);
    bool DragFloat3(const char* label, float v[3], float v_speed = 1.0f, float v_min = 0.0f, float v_max = 0.0f,
        const char* format = "%.3f", ImGuiSliderFlags flags = 0);
    bool DragFloat4(const char* label, float v[4], float v_speed = 1.0f, float v_min = 0.0f, float v_max = 0.0f,
        const char* format = "%.3f", ImGuiSliderFlags flags = 0);
    bool DragFloatRange2(const char* label, float* v_current_min, float* v_current_max, float v_speed = 1.0f,
        float v_min = 0.0f, float v_max = 0.0f, const char* format = "%.3f", const char* format_max = nullptr,
        ImGuiSliderFlags flags = 0);
    bool DragInt(const char* label, int* v, float v_speed = 1.0f, int v_min = 0, int v_max = 0, const char* format = "%d",
        ImGuiSliderFlags flags = 0);
    bool DragScalar(const char* label, ImGuiDataType data_type, void* p_data, float v_speed = 1.0f, const void* p_min = nullptr,
        const void* p_max = nullptr, const char* format = nullptr, ImGuiSliderFlags flags = 0);
    bool DragScalarN(const char* label, ImGuiDataType data_type, void* p_data, int components, float v_speed = 1.0f,
        const void* p_min = nullptr, const void* p_max = nullptr, const char* format = nullptr, ImGuiSliderFlags flags = 0);
    bool SliderFloat(const char* label, float* v, float v_min, float v_max, const char* format = "%.3f", ImGuiSliderFlags flags = 0);
    bool SliderFloat3(const char* label, float v[3], float v_min, float v_max, const char* format = "%.3f",
        ImGuiSliderFlags flags = 0);
    bool SliderInt(const char* label, int* v, int v_min, int v_max, const char* format = "%d", ImGuiSliderFlags flags = 0);
    bool SliderScalar(const char* label, ImGuiDataType data_type, void* p_data, const void* p_min, const void* p_max,
        const char* format = nullptr, ImGuiSliderFlags flags = 0);
    bool InputText(const char* label, char* buf, size_t buf_size, ImGuiInputTextFlags flags = 0,
        ImGuiInputTextCallback callback = nullptr, void* user_data = nullptr);
    bool InputTextWithHint(const char* label, const char* hint, char* buf, size_t buf_size, ImGuiInputTextFlags flags = 0,
        ImGuiInputTextCallback callback = nullptr, void* user_data = nullptr);
    bool InputFloat(const char* label, float* v, float step = 0.0f, float step_fast = 0.0f, const char* format = "%.3f",
        ImGuiInputTextFlags flags = 0);
    bool InputFloat3(const char* label, float v[3], const char* format = "%.3f", ImGuiInputTextFlags flags = 0);
    bool InputInt(const char* label, int* v, int step = 1, int step_fast = 100, ImGuiInputTextFlags flags = 0);
    bool InputScalar(const char* label, ImGuiDataType data_type, void* p_data, const void* p_step = nullptr,
        const void* p_step_fast = nullptr, const char* format = nullptr, ImGuiInputTextFlags flags = 0);
    bool ColorEdit3(const char* label, float col[3], ImGuiColorEditFlags flags = 0);
    bool ColorEdit4(const char* label, float col[4], ImGuiColorEditFlags flags = 0);
    // Text that never leaves the panel (2026-12-25): inside a Scope, a single line wider than the room left ends in "..."
    // and shows in full on hover, as the labels do. Multi-line text wraps at the panel edge; outside a Scope text is drawn as ImGui draws it.
    bool TextActive();
    void TextUnformatted(const char* text, const char* text_end = nullptr);
    void Text(const char* fmt, ...) IM_FMTARGS(1);
    void TextDisabled(const char* fmt, ...) IM_FMTARGS(1);
    void TextColored(const ImVec4& col, const char* fmt, ...) IM_FMTARGS(2);
    // A name, path or status line: "..." inside a Scope, wrapped (ImGui::TextWrapped) anywhere else.
    void TextLine(const char* fmt, ...) IM_FMTARGS(1);
    // Buttons narrower than their text: the frame stops at the panel edge and the text ends in "...".
    bool Button(const char* label, const ImVec2& size = ImVec2(0.0f, 0.0f));
    bool SmallButton(const char* label);
    // Headers and tree nodes whose label does not fit: the label ends in "..." (the arrow and open state are unchanged).
    bool CollapsingHeader(const char* label, ImGuiTreeNodeFlags flags = 0);
    bool CollapsingHeader(const char* label, bool* p_visible, ImGuiTreeNodeFlags flags = 0);
    bool TreeNode(const char* label);
    bool TreeNodeEx(const char* label, ImGuiTreeNodeFlags flags = 0);
    bool TreeNode(const char* str_id, const char* fmt, ...) IM_FMTARGS(2);
    bool TreeNode(const void* ptr_id, const char* fmt, ...) IM_FMTARGS(2);
    bool TreeNodeEx(const char* str_id, ImGuiTreeNodeFlags flags, const char* fmt, ...) IM_FMTARGS(3);
    bool TreeNodeEx(const void* ptr_id, ImGuiTreeNodeFlags flags, const char* fmt, ...) IM_FMTARGS(3);
}
