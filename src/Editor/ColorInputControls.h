#pragma once

#include "Renderer/ColorPurity.h"
#include "Renderer/UiWideColor.h"
#include "Editor/SliderInput.h"

#include <cstring>
#include <imgui.h>

#include <algorithm>
#include <optional>
#include <cmath>
#include "Editor/InspectorLayout.h"

// Working color space CS10/CS10c: the input-mode dropdown, the color widget for the mode and the Purity slider, shared by
// the Light inspector, the material Emission section and the decal material's emission color. Each function edits the
// caller's values in place and reports whether they changed this frame and whether an edit gesture finished (for history).
namespace ColorInputControls
{
    struct Options
    {
        // Offer Kelvin (lights) and Wavelength (lights and emission colors).
        bool kelvin = false;
        bool wavelength = true;
        // sRGB values are stored sRGB-encoded (decal colors); otherwise linear.
        bool srgbEncoded = false;
        // ColorEdit flags for the sRGB picker.
        ImGuiColorEditFlags srgbFlags = 0;
    };

    struct Result
    {
        bool changed = false;
        bool finished = false;

        Result& operator|=(const Result& other)
        {
            changed |= other.changed;
            finished |= other.finished;
            return *this;
        }
    };

    inline float EncodeSrgb(float value)
    {
        value = std::clamp(value, 0.0f, 1.0f);
        return value <= 0.0031308f ? value * 12.92f : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
    }

    inline float DecodeSrgb(float value)
    {
        return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
    }

    // The stored numbers as the color model reads them (linear).
    inline void Linear(const float* stored, const ColorInput& input, const Options& options, float* linear)
    {
        const bool encoded = options.srgbEncoded && input.mode != ColorInputMode::DisplayP3 && input.mode != ColorInputMode::Rec2020;

        for(int channel = 0; channel < 3; ++channel)
        {
            linear[channel] = encoded ? DecodeSrgb(stored[channel]) : stored[channel];
        }
    }

    inline void Store(const float* linear, const ColorInput& input, const Options& options, float* stored)
    {
        const bool encoded = options.srgbEncoded && input.mode != ColorInputMode::DisplayP3 && input.mode != ColorInputMode::Rec2020;

        for(int channel = 0; channel < 3; ++channel)
        {
            stored[channel] = encoded ? EncodeSrgb(linear[channel]) : std::clamp(linear[channel], 0.0f, 1.0f);
        }
    }

    // Kelvin / Wavelength: the RGB field holds the sRGB preview (older readers and level proxies see a sensible color).
    inline void RefreshPreview(float* stored, const ColorInput& input, const Options& options)
    {
        if(input.mode != ColorInputMode::Kelvin && input.mode != ColorInputMode::Wavelength)
        {
            return;
        }

        ColorInput plain = input;
        plain.purity = 0.0f;
        float preview[3] = {};
        ColorSpace::PreviewAuthored(stored, plain, preview);
        Store(preview, input, options, stored);
    }

    inline Result ModeCombo(const char* label, float* stored, ColorInput& input, const Options& options)
    {
        Result result;
        // The numbers are linear except a decal's sRGB color (stored sRGB-encoded, as decal materials always were).
        const char* names[] = {options.srgbEncoded ? "sRGB (Rec.709)" : "Linear sRGB (Rec.709)", "Linear Display P3",
            "Linear Rec.2020", "Kelvin", "Wavelength"};
        int mode = static_cast<int>(input.mode);

        if(InspectorLayout::BeginCombo(label, names[mode]))
        {
            for(int candidate = 0; candidate < 5; ++candidate)
            {
                const ColorInputMode value = static_cast<ColorInputMode>(candidate);

                if((value == ColorInputMode::Kelvin && !options.kelvin) || (value == ColorInputMode::Wavelength && !options.wavelength))
                {
                    continue;
                }

                if(ImGui::Selectable(names[candidate], candidate == mode) && candidate != mode)
                {
                    // Convert so the color stays the same (inside the target's gamut; beyond it, brought inside at its hue).
                    float linear[3];
                    Linear(stored, input, options, linear);
                    ColorInput from = input;
                    ColorSpace::ConvertInputMode(linear, from, value, 1.0f);
                    input.mode = value;
                    Store(linear, input, options, stored);
                    RefreshPreview(stored, input, options);
                    result.changed = result.finished = true;
                }
            }

            ImGui::EndCombo();
        }

        ImGui::SetItemTooltip("How the color is entered: %s, linear Display P3 or Rec.2020 numbers (for colors beyond "
            "sRGB), %s"
            "Switching keeps the color; a color beyond the new gamut is brought inside at the same hue.",
            options.srgbEncoded ? "sRGB (the numbers are sRGB-encoded)" : "linear sRGB (Rec.709 primaries; the picker shows and "
            "edits it perceptually)",
            options.kelvin ? "Kelvin (a black body's color), Wavelength (a spectral color, 380-700 nm). " :
            options.wavelength ? "Wavelength (a spectral color, 380-700 nm). " : "");
        return result;
    }

    // A linear color (albedo, tint or emission color in [0, 1]). ImGui treats color floats as display (sRGB-encoded)
    // values, so its own ColorEdit3 would show a linear 0.5 as display 0.5 (too dark) and its wheel would edit linear
    // values. Here the numbers stay linear (what is stored) and the swatch and picker show and edit an sRGB-encoded copy
    // (perceptual editing; the picker shows 0-255 sRGB codes and hex). finished: the gesture ended (numbers or picker).
    // offerNone (2026-12-24): the color tints a texture, so its picker starts with a "None" button that sets white (the
    // texture shows as it is, no tint).
    inline Result LinearColorEdit(const char* label, float* linear, bool offerNone = false)
    {
        Result result;
        // Inspector rows: the visible label goes in the row's left column instead of after the swatch.
        const char* labelEnd = std::strstr(label, "##");
        std::optional<InspectorLayout::Row> row;

        if(labelEnd != label && InspectorLayout::Active())
        {
            row.emplace(label);
        }

        ImGui::PushID(label);
        const float width = ImGui::CalcItemWidth();
        const float swatch = ImGui::GetFrameHeight();
        const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
        ImGui::SetNextItemWidth((std::max)(width - swatch - spacing, 1.0f));
        result.changed = InspectorLayout::DragFloat3("##linear", linear, 0.005f, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetItemTooltip("Linear red, green, blue, as the renderer uses them. The swatch shows the color as it looks.");
        ImGui::SameLine(0.0f, spacing);
        float encoded[3] = {EncodeSrgb(linear[0]), EncodeSrgb(linear[1]), EncodeSrgb(linear[2])};

        const ImGuiColorEditFlags swatchFlags = ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel |
            ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_Uint8 | (offerNone ? ImGuiColorEditFlags_NoPicker | ImGuiColorEditFlags_NoTooltip : 0);

        if(InspectorLayout::ColorEdit3("##picker", encoded, swatchFlags))
        {
            for(int channel = 0; channel < 3; ++channel)
            {
                linear[channel] = std::clamp(DecodeSrgb(encoded[channel]), 0.0f, 1.0f);
            }

            result.changed = true;
        }

        // HDR output: the swatch with the float color (8-bit vertex colors quantize it). Linear sRGB in [0, 1] is inside sRGB, so
        // the UI target's value is the plain sRGB encoding.
        const float exact[3] = {EncodeSrgb(linear[0]), EncodeSrgb(linear[1]), EncodeSrgb(linear[2])};
        UiWideColor::FillLastItem(exact);

        // The tint picker: "None" first, then the usual picker (the swatch opens it, as ImGui's own picker opens).
        if(offerNone)
        {
            const bool none = linear[0] == 1.0f && linear[1] == 1.0f && linear[2] == 1.0f;

            if(ImGui::IsItemHovered())
            {
                ImGui::SetTooltip(none ? "No tint: the texture shows as it is. Click to pick a tint." :
                    "Tint: multiplies the texture. Click to pick, or choose None.");
            }

            if(ImGui::IsItemClicked(ImGuiMouseButton_Left))
            {
                ImGui::OpenPopup("##tintPicker");
            }

            if(ImGui::BeginPopup("##tintPicker"))
            {
                ImGui::BeginDisabled(none);

                if(InspectorLayout::Button(none ? "None (no tint)" : "None", ImVec2(ImGui::GetContentRegionAvail().x, 0.0f)))
                {
                    linear[0] = linear[1] = linear[2] = 1.0f;
                    encoded[0] = encoded[1] = encoded[2] = 1.0f;
                    result.changed = true;
                    ImGui::CloseCurrentPopup();
                }

                ImGui::EndDisabled();
                ImGui::SetItemTooltip("No tint: white, so the texture shows as it is.");
                ImGui::Separator();

                if(ImGui::ColorPicker3("##tintPickerWheel", encoded, ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_Uint8 |
                    ImGuiColorEditFlags_NoSidePreview))
                {
                    for(int channel = 0; channel < 3; ++channel)
                    {
                        linear[channel] = std::clamp(DecodeSrgb(encoded[channel]), 0.0f, 1.0f);
                    }

                    result.changed = true;
                }

                ImGui::EndPopup();
            }
        }

        // The picker popup's edits end without a deactivation on this item: an edit is finished once nothing is active.
        ImGuiStorage* storage = ImGui::GetStateStorage();
        const ImGuiID editing = ImGui::GetID("##editing");

        if(result.changed)
        {
            storage->SetBool(editing, true);
        }

        if(storage->GetBool(editing, false) && !ImGui::IsAnyItemActive())
        {
            storage->SetBool(editing, false);
            result.finished = true;
        }

        // The label's visible part only, as ImGui's own widgets do: a hidden "##" label drew its literal text, which pushed the
        // Material Details' inline texture box under the scrollbar (clicks missed it) and its filename out of view.
        if(labelEnd != label && !row)
        {
            ImGui::SameLine(0.0f, spacing);
            InspectorLayout::TextUnformatted(label, labelEnd);
        }

        ImGui::PopID();
        return result;
    }

    // The swatch. SDR output: the color (purity included) brought inside sRGB at its hue, with a marker when it is beyond sRGB.
    // HDR output: the color as the project renders it, with its float value (UiWideColor: a Rec.2020 project's color beyond
    // sRGB as it is, compressed into the display's gamut like the scene), with a marker when the swatch cannot show it as it is.
    inline void Swatch(const char* id, const float* stored, const ColorInput& input, const Options& options)
    {
        float linear[3];
        Linear(stored, input, options, linear);
        float preview[3] = {};
        bool beyond = ColorSpace::PreviewAuthored(linear, input, preview);
        const ImVec4 color(EncodeSrgb(preview[0]), EncodeSrgb(preview[1]), EncodeSrgb(preview[2]), 1.0f);
        ImGui::ColorButton(id, color, ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoPicker);
        const UiWideColor::State& wide = UiWideColor::Current();
        const bool rec2020 = ColorSpace::WorkingIsRec2020();

        if(wide.hdr)
        {
            const HdrOutputMath::HdrSwatch swatch = HdrOutputMath::ResolveHdrSwatch(linear, input, rec2020, wide.gamut,
                wide.uiWhiteNits);
            UiWideColor::FillLastItem(swatch.encoded);
            beyond = swatch.beyond;
        }

        if(!beyond)
        {
            return;
        }

        ImGui::SameLine();

        if(wide.hdr && rec2020)
        {
            InspectorLayout::TextDisabled("beyond display");
            ImGui::SetItemTooltip("This color is outside what this display shows (%s). The swatch shows it compressed into the "
                "display's gamut at the same hue, as the scene does.", wide.gamut.name.c_str());
        }
        else
        {
            InspectorLayout::TextDisabled("beyond sRGB");
            ImGui::SetItemTooltip("This color is outside sRGB. The swatch shows it brought inside sRGB at the same hue; a "
                "Rec.2020 project renders it as it is (strongest on HDR displays).");
        }
    }

    // The widget for the mode. sRGB: the usual picker. Display P3 / Rec.2020: three linear numbers and the swatch. Kelvin and
    // Wavelength: one number and the swatch.
    inline Result ColorWidget(const char* label, float* stored, ColorInput& input, const Options& options)
    {
        Result result;
        ImGui::PushID(label);

        switch(input.mode)
        {
        case ColorInputMode::Srgb:
            if(options.srgbEncoded)
            {
                // Stored sRGB-encoded (decals): ImGui shows the numbers as display values, which they are.
                result.changed = InspectorLayout::ColorEdit3(label, stored, options.srgbFlags);
                result.finished = ImGui::IsItemDeactivatedAfterEdit();
            }
            else
            {
                result = LinearColorEdit(label, stored);
            }

            if(input.purity > 0.0f)
            {
                Swatch("##purity", stored, input, options);
            }

            break;
        case ColorInputMode::DisplayP3:
        case ColorInputMode::Rec2020:
        {
            result.changed = InspectorLayout::DragFloat3(label, stored, 0.005f, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            result.finished = ImGui::IsItemDeactivatedAfterEdit();
            ImGui::SetItemTooltip(input.mode == ColorInputMode::DisplayP3 ? "Linear Display P3 (D65) red, green, blue." :
                "Linear Rec.2020 red, green, blue.");
            Swatch("##swatch", stored, input, options);
            break;
        }
        case ColorInputMode::Kelvin:
            result.changed = InspectorLayout::DragFloat(label, &input.kelvin, 10.0f, ColorInput::MinimumKelvin, ColorInput::MaximumKelvin,
                "%.0f K", ImGuiSliderFlags_AlwaysClamp);
            result.finished = ImGui::IsItemDeactivatedAfterEdit();
            ImGui::SetItemTooltip("Color temperature: a black body's color (1900 K candle, 2700 K warm bulb, 6500 K daylight).");
            Swatch("##swatch", stored, input, options);
            break;
        case ColorInputMode::Wavelength:
            result.changed = InspectorLayout::DragFloat(label, &input.wavelength, 0.5f, ColorInput::MinimumWavelength,
                ColorInput::MaximumWavelength, "%.1f nm", ImGuiSliderFlags_AlwaysClamp);
            result.finished = ImGui::IsItemDeactivatedAfterEdit();
            ImGui::SetItemTooltip("A spectral color (589 nm sodium, 633 nm HeNe laser), at the Rec.2020 edge with its hue.");
            Swatch("##swatch", stored, input, options);
            break;
        }

        if(result.changed)
        {
            RefreshPreview(stored, input, options);
        }

        ImGui::PopID();
        return result;
    }

    inline Result PuritySlider(const char* label, ColorInput& input)
    {
        Result result;
        result.changed = SliderInput::SliderFloat(label, &input.purity, 0.0f, ColorSpace::MaximumPurity, "%.2f",
            ImGuiSliderFlags_AlwaysClamp);
        result.finished = ImGui::IsItemDeactivatedAfterEdit();
        ImGui::SetItemTooltip("How pure the color is beyond sRGB; visible in Rec.2020 projects, strongest on HDR displays.\n"
            "0 keeps the color as entered; 1 is the purest color of the same hue Rec.2020 holds (same brightness).");
        return result;
    }
}
