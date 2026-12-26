#include "Editor/PostProcessControls.h"
#include "Editor/InspectorLayout.h"

#include "Editor/ColorInputControls.h"
#include "Editor/SliderInput.h"

#include <imgui.h>

#include <algorithm>
#include <cstring>

namespace
{
    void Tooltip(const char* text)
    {
        if(text != nullptr && ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s", text);
        }
    }

    bool Check(const char* label, bool& value, const char* tooltip = nullptr)
    {
        const bool changed = InspectorLayout::Checkbox(label, &value);
        Tooltip(tooltip);
        return changed;
    }

    bool Slider(const char* label, float& value, float minimum, float maximum, const char* format, const char* tooltip = nullptr,
        ImGuiSliderFlags flags = 0)
    {
        SliderInput::SliderFloat(label, &value, minimum, maximum, format, flags);
        const bool finished = ImGui::IsItemDeactivatedAfterEdit();
        Tooltip(tooltip);
        return finished;
    }

    bool Slider3(const char* label, std::array<float, 3>& value, float minimum, float maximum, const char* format,
        const char* tooltip = nullptr)
    {
        InspectorLayout::SliderFloat3(label, value.data(), minimum, maximum, format);
        const bool finished = ImGui::IsItemDeactivatedAfterEdit();
        Tooltip(tooltip);
        return finished;
    }

    bool Text(const char* label, std::string& value, const char* tooltip = nullptr)
    {
        char buffer[1024] = {};
        std::strncpy(buffer, value.c_str(), sizeof(buffer) - 1);
        InspectorLayout::InputText(label, buffer, sizeof(buffer));
        const bool finished = ImGui::IsItemDeactivatedAfterEdit();
        Tooltip(tooltip);

        if(finished)
        {
            value = buffer;
        }

        return finished;
    }

    bool BloomControls(PostLook& look)
    {
        bool finished = Check("Bloom", look.bloom,
            "Energy-conserving bloom: every pixel spreads a little of its light like a real lens (a sharp core and a long faint\n"
            "tail). Mixed with the image, not added, so the scene never gets brighter and the exposure does not change. No threshold.");
        ImGui::BeginDisabled(!look.bloom);
        finished = Slider("Bloom Strength", look.bloomStrength, 0.0f, 0.25f, "%.3f",
            "The share of the image replaced by its bloom (0.02-0.04 is a clean lens; more reads as haze or a soft filter).",
            ImGuiSliderFlags_Logarithmic) || finished;
        finished = Slider("Bloom Spread", look.bloomSpread, 0.0f, 4.0f, "%.2f",
            "The weight of the wide levels: 1 is a lens-like point spread, more is hazier, less keeps the glow tight.") || finished;
        ImGui::EndDisabled();
        return finished;
    }

    bool GlareControls(PostLook& look)
    {
        bool finished = Check("Sun Glare", look.glare,
            "The sun's diffraction star, from the camera's aperture blades, scaled by how much of the sun's disc is visible (it\n"
            "fades behind poles and leaves and vanishes indoors).");
        ImGui::BeginDisabled(!look.glare);
        finished = Slider("Glare Strength", look.glareStrength, 0.0f, 10.0f, "%.2f", nullptr, ImGuiSliderFlags_Logarithmic) || finished;
        ImGui::EndDisabled();
        return finished;
    }

    bool HalationControls(PostLook& look)
    {
        bool finished = Check("Halation", look.halation,
            "Film halation: a tinted glow just around bright edges (light reflected by the film base), from the bloom's tight levels.");
        ImGui::BeginDisabled(!look.halation);
        finished = Slider("Halation Amount", look.halationAmount, 0.0f, 4.0f, "%.2f") || finished;
        finished = ColorInputControls::LinearColorEdit("Halation Tint", look.halationTint.data()).finished || finished;
        ImGui::EndDisabled();
        return finished;
    }

    bool GhostControls(PostLook& look)
    {
        bool finished = Check("Sun Ghosts", look.ghosts,
            "Lens-flare ghosts of the sun along the line through the image centre, scaled by the sun's visibility.");
        ImGui::BeginDisabled(!look.ghosts);
        finished = Slider("Ghost Strength", look.ghostStrength, 0.0f, 10.0f, "%.2f", nullptr, ImGuiSliderFlags_Logarithmic) || finished;
        ImGui::EndDisabled();
        return finished;
    }

    bool GradingControls(PostLook& look, bool lutAllowed)
    {
        bool finished = Check("Color Grading", look.grading,
            "A scene-referred grade after the exposure and before the tone mapper, so one grade serves SDR and HDR.");
        ImGui::BeginDisabled(!look.grading);
        finished = PostProcessControls::DrawGrade(look.grade, lutAllowed) || finished;
        ImGui::EndDisabled();
        return finished;
    }
}

bool PostProcessControls::DrawGrade(PostGrade& grade, bool lutAllowed)
{
    ImGui::PushID("Grade");
    bool finished = Slider("Temperature (K)", grade.temperature, PostGrade::MinimumTemperature, PostGrade::MaximumTemperature, "%.0f",
        "White balance: the color temperature that becomes white. Lower than the light warms nothing: it cools the image (as a\n"
        "camera's white balance does). 6500 K is neutral.", ImGuiSliderFlags_Logarithmic);
    finished = Slider("Tint", grade.tint, -1.0f, 1.0f, "%.2f", "White balance green (-) to magenta (+).") || finished;
    finished = Slider("Exposure (EV)", grade.exposure, -10.0f, 10.0f, "%.2f", "On top of the camera's exposure.") || finished;
    finished = Slider("Contrast", grade.contrast, 0.0f, 4.0f, "%.2f", "Log contrast around mid-grey (0.18).") || finished;
    finished = Slider("Saturation", grade.saturation, 0.0f, 4.0f, "%.2f", "Chroma scaling in ICtCp (keeps hue and brightness).") ||
        finished;
    finished = Slider("Vibrance", grade.vibrance, -1.0f, 1.0f, "%.2f", "Raises dull colors more than already saturated ones.") ||
        finished;

    if(InspectorLayout::TreeNode("Lift / Gamma / Gain"))
    {
        finished = Slider3("Lift", grade.lift, -1.0f, 1.0f, "%.3f", "ASC CDL offset per channel (shadows).") || finished;
        finished = Slider3("Gamma", grade.gamma, 0.1f, 10.0f, "%.3f", "ASC CDL power per channel (midtones).") || finished;
        finished = Slider3("Gain", grade.gain, 0.0f, 10.0f, "%.3f", "ASC CDL slope per channel (highlights).") || finished;
        ImGui::TreePop();
    }

    if(InspectorLayout::TreeNode("Channel Mixer"))
    {
        finished = Slider3("Red Out", grade.mixRed, -4.0f, 4.0f, "%.2f", "Output red from input red, green and blue.") || finished;
        finished = Slider3("Green Out", grade.mixGreen, -4.0f, 4.0f, "%.2f") || finished;
        finished = Slider3("Blue Out", grade.mixBlue, -4.0f, 4.0f, "%.2f") || finished;
        ImGui::TreePop();
    }

    if(lutAllowed)
    {
        finished = Text("LUT (.cube)", grade.lut,
            "A project-relative .cube LUT (DaVinci Resolve), graded against Engine's exported grading frame; applied after the\n"
            "controls above.") || finished;
        ImGui::BeginDisabled(grade.lut.empty());
        finished = Slider("LUT Strength", grade.lutStrength, 0.0f, 1.0f, "%.2f") || finished;
        ImGui::EndDisabled();
    }

    if(InspectorLayout::SmallButton("Reset Grade"))
    {
        const std::string lut = grade.lut;
        grade = PostGrade{};
        grade.lut = lut;
        finished = true;
    }

    ImGui::PopID();
    return finished;
}

bool PostProcessControls::DrawLook(PostLook& look, bool lutAllowed)
{
    ImGui::PushID("PostLook");
    bool finished = BloomControls(look);
    finished = GlareControls(look) || finished;
    finished = HalationControls(look) || finished;
    finished = GhostControls(look) || finished;
    finished = GradingControls(look, lutAllowed) || finished;
    ImGui::PopID();
    return finished;
}

bool PostProcessControls::DrawLens(CameraLens& lens)
{
    ImGui::PushID("Lens");
    bool finished = false;

    if(InspectorLayout::TreeNode("Sensor and Aperture"))
    {
        finished = Slider("Sensor Width (mm)", lens.sensorWidth, CameraLens::MinimumSensorMillimeters, CameraLens::MaximumSensorMillimeters,
            "%.1f", "Full frame is 36 x 24 mm. With the field of view it gives the focal length.") || finished;
        finished = Slider("Sensor Height (mm)", lens.sensorHeight, CameraLens::MinimumSensorMillimeters,
            CameraLens::MaximumSensorMillimeters, "%.1f") || finished;
        int blades = static_cast<int>(lens.bladeCount);
        SliderInput::SliderInt("Aperture Blades", &blades, static_cast<int>(CameraLens::MinimumBlades),
            static_cast<int>(CameraLens::MaximumBlades));
        lens.bladeCount = static_cast<std::uint32_t>(std::clamp(blades, int(CameraLens::MinimumBlades), int(CameraLens::MaximumBlades)));
        finished = ImGui::IsItemDeactivatedAfterEdit() || finished;
        Tooltip("The bokeh's shape and the sun glare's star (odd counts give twice as many spikes).");
        finished = Slider("Blade Rotation (rad)", lens.bladeRotation, -3.14159f, 3.14159f, "%.2f") || finished;
        ImGui::TreePop();
    }

    finished = Check("Depth of Field", lens.depthOfField,
        "Focus blur from a thin lens: the sensor, the focal length from the field of view, the exposure's aperture (f-number) and\n"
        "the focus distance; or hand-set Artist Ranges.") || finished;

    if(lens.depthOfField)
    {
        ImGui::Indent();
        int mode = static_cast<int>(lens.focusMode);
        const char* modes[] = {"Physical Lens", "Artist Ranges"};

        if(InspectorLayout::Combo("Focus Mode", &mode, modes, 2))
        {
            lens.focusMode = static_cast<LensFocusMode>(mode);
            finished = true;
        }

        finished = Slider("Focus Distance (m)", lens.focusDistance, CameraLens::MinimumFocusDistance, 1000.0f, "%.2f", nullptr,
            ImGuiSliderFlags_Logarithmic) || finished;
        finished = Check("Autofocus", lens.autofocus, "Focus follows the depth at the centre of the image, smoothed.") || finished;

        if(lens.autofocus)
        {
            finished = Slider("Autofocus Speed", lens.autofocusSpeed, 0.0f, 100.0f, "%.1f", "How fast focus follows (1/s).",
                ImGuiSliderFlags_Logarithmic) || finished;
        }

        if(lens.focusMode == LensFocusMode::ArtistRanges)
        {
            finished = Slider("Near Blur End (m)", lens.nearBlurEnd, 0.0f, 1000.0f, "%.2f", "Fully blurred nearer than this.",
                ImGuiSliderFlags_Logarithmic) || finished;
            finished = Slider("Near Sharp Start (m)", lens.nearSharpStart, 0.0f, 1000.0f, "%.2f", nullptr, ImGuiSliderFlags_Logarithmic) ||
                finished;
            finished = Slider("Far Sharp End (m)", lens.farSharpEnd, 0.0f, 10000.0f, "%.2f", nullptr, ImGuiSliderFlags_Logarithmic) ||
                finished;
            finished = Slider("Far Blur Start (m)", lens.farBlurStart, 0.0f, 10000.0f, "%.2f", "Fully blurred beyond this.",
                ImGuiSliderFlags_Logarithmic) || finished;
            finished = Slider("Maximum Blur (% height)", lens.maximumBlur, 0.0f, CameraLens::MaximumArtistBlur, "%.2f") || finished;
        }

        ImGui::Unindent();
    }

    finished = Check("Motion Blur", lens.motionBlur,
        "Moving objects smear along their own path over the shutter (camera motion alone never blurs). Objects the camera\n"
        "tracks stay sharp, as in real footage.") || finished;

    if(lens.motionBlur)
    {
        ImGui::Indent();
        finished = Slider("Shutter Angle (deg)", lens.shutterAngle, CameraLens::MinimumShutterAngle, CameraLens::MaximumShutterAngle,
            "%.0f", "360 smears over the whole frame's travel; 180 is the film standard (half).") || finished;
        int style = static_cast<int>(lens.motionBlurStyle);
        const char* styles[] = {"True Shutter", "Trail"};

        if(InspectorLayout::Combo("Style", &style, styles, 2))
        {
            lens.motionBlurStyle = static_cast<MotionBlurStyle>(style);
            finished = true;
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("True Shutter: the object smears over its travel (its front edge is see-through, as on film).\n"
                "Trail: the object stays solid where it is; the streak only fades out behind it.");
        }
        ImGui::Unindent();
    }

    finished = Check("Chromatic Aberration", lens.chromaticAberration,
        "Lateral color fringes growing toward the edges (none at the centre).") || finished;

    if(lens.chromaticAberration)
    {
        ImGui::Indent();
        finished = Slider("Aberration (%)", lens.chromaticAberrationAmount, 0.0f, 5.0f, "%.2f",
            "Red-blue separation at the corner, in percent of the half diagonal.") || finished;
        ImGui::Unindent();
    }

    finished = Check("Vignette", lens.vignette, "The lens's natural cos^4 falloff plus an artistic darkening toward the corners.") ||
        finished;

    if(lens.vignette)
    {
        ImGui::Indent();
        finished = Slider("Vignette Amount", lens.vignetteAmount, 0.0f, 1.0f, "%.2f") || finished;
        ImGui::Unindent();
    }

    finished = Check("Distortion", lens.distortion, "Barrel (+) or pincushion (-) distortion; the image is overscanned while on.") ||
        finished;

    if(lens.distortion)
    {
        ImGui::Indent();
        finished = Slider("Distortion Amount", lens.distortionAmount, -0.5f, 0.5f, "%.3f") || finished;
        ImGui::Unindent();
    }

    finished = Check("Grain", lens.grain, "Sensor grain in linear light before the tone curve, animated (blue noise).") || finished;

    if(lens.grain)
    {
        ImGui::Indent();
        finished = Slider("Grain Amount", lens.grainAmount, 0.0f, 2.0f, "%.2f") || finished;
        finished = Slider("Grain Size (px)", lens.grainSize, 0.5f, 8.0f, "%.2f") || finished;
        finished = Check("Grain Follows ISO", lens.grainIsoLink, "The camera's ISO scales the grain (ISO 100 = the amount).") ||
            finished;
        ImGui::Unindent();
    }

    finished = Check("Lens Dirt", lens.lensDirt, "A dirt texture lit by the wide bloom: it shows only where bright light reaches the lens.") ||
        finished;

    if(lens.lensDirt)
    {
        ImGui::Indent();
        finished = Text("Dirt Texture", lens.lensDirtTexture, "A project-relative texture.") || finished;
        finished = Slider("Dirt Intensity", lens.lensDirtIntensity, 0.0f, 100.0f, "%.2f", nullptr, ImGuiSliderFlags_Logarithmic) ||
            finished;
        ImGui::Unindent();
    }

    ImGui::PopID();
    return finished;
}

bool PostProcessControls::DrawVolume(PostVolumeComponent& volume)
{
    ImGui::PushID("PostVolume");
    bool finished = Check("Enabled", volume.enabled);
    int shape = static_cast<int>(volume.shape);
    const char* shapes[] = {"Box", "Sphere"};

    if(InspectorLayout::Combo("Shape", &shape, shapes, 2))
    {
        volume.shape = static_cast<PostVolumeShape>(shape);
        finished = true;
    }

    Tooltip("The object's unit box (1 m cube) or unit sphere (1 m across) under its transform: scale the object to size it.");
    finished = Slider("Blend Distance (m)", volume.blendDistance, 0.0f, PostVolumeComponent::MaximumBlendDistance, "%.2f",
        "Outside the shape, its influence fades out over this distance.", ImGuiSliderFlags_Logarithmic) || finished;
    int priority = volume.priority;
    InspectorLayout::InputInt("Priority", &priority, 0, 0);
    volume.priority = priority;
    finished = ImGui::IsItemDeactivatedAfterEdit() || finished;
    Tooltip("Higher priority volumes apply over lower ones.");
    finished = Slider("Weight", volume.weight, 0.0f, 1.0f, "%.2f") || finished;

    ImGui::SeparatorText("Overrides");
    InspectorLayout::TextDisabled("Each checked group replaces the look outside the volume.");
    PostLook& look = volume.look;

    finished = Check("Override Bloom", volume.overrideBloom) || finished;
    if(volume.overrideBloom)
    {
        ImGui::Indent();
        finished = BloomControls(look) || finished;
        ImGui::Unindent();
    }

    finished = Check("Override Sun Glare", volume.overrideGlare) || finished;
    if(volume.overrideGlare)
    {
        ImGui::Indent();
        finished = GlareControls(look) || finished;
        ImGui::Unindent();
    }

    finished = Check("Override Halation", volume.overrideHalation) || finished;
    if(volume.overrideHalation)
    {
        ImGui::Indent();
        finished = HalationControls(look) || finished;
        ImGui::Unindent();
    }

    finished = Check("Override Sun Ghosts", volume.overrideGhosts) || finished;
    if(volume.overrideGhosts)
    {
        ImGui::Indent();
        finished = GhostControls(look) || finished;
        ImGui::Unindent();
    }

    finished = Check("Override Color Grading", volume.overrideGrading) || finished;
    if(volume.overrideGrading)
    {
        ImGui::Indent();
        finished = GradingControls(look, false) || finished;
        ImGui::Unindent();
    }

    ImGui::PopID();
    return finished;
}
