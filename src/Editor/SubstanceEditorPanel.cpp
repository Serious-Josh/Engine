#include "Editor/SubstanceEditorPanel.h"
#include "Editor/InspectorLayout.h"

#include "Editor/ColorInputControls.h"
#include "Editor/SliderInput.h"
#include "Project/ProjectPaths.h"
#include "Renderer/Matter/MatterReference.h"
#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <cmath>
#include <cstdio>
#include <span>

namespace
{
    template<typename Enum>
    bool EnumCombo(const char* label, Enum& value, std::span<const char* const> labels)
    {
        int index = std::clamp(static_cast<int>(value), 0, static_cast<int>(labels.size()) - 1);

        if(InspectorLayout::Combo(label, &index, labels.data(), static_cast<int>(labels.size())))
        {
            value = static_cast<Enum>(index);
            return true;
        }

        return false;
    }

    bool Feature(std::uint32_t& features, std::uint32_t bit, const char* label)
    {
        bool on = (features & bit) != 0;

        if(InspectorLayout::Checkbox(label, &on))
        {
            features = on ? (features | bit) : (features & ~bit);
            return true;
        }

        return false;
    }

    bool Reference(const char* label, std::string& reference)
    {
        char buffer[128] = {};
        const std::size_t length = (std::min)(reference.size(), sizeof(buffer) - 1);
        std::copy_n(reference.data(), length, buffer);

        if(InspectorLayout::InputText(label, buffer, sizeof(buffer)))
        {
            reference = buffer;
            return true;
        }

        ImGui::SetItemTooltip("An asset reference (asset:<id>), or empty.");
        return false;
    }

    // MP1: a droplet as the scene capture decides it (SceneMatterCapture.cpp): phase-changing, and freezing or round and boiling.
    bool PreviewLiquid(const SubstanceData& substance)
    {
        return (substance.features & SubstanceFeature::PhaseChange) != 0 && (!substance.frozenSubstance.empty() ||
            (substance.meltedSubstance.empty() && substance.shape == SubstanceShape::Sphere && substance.latentHeatVaporization > 0.0f));
    }

    // Matter MP3b: the sprite swatch in the studio view's corner: the sprite's shape in its albedo over a mid-grey and a dark
    // square (blend: over; additive: added), its shape and blend named under it, on an opaque backing (the view's image can be
    // brighter than white: a translucent one would not hide it).
    void Swatch(const SubstanceData& substance, const ImVec2& corner)
    {
        constexpr float Size = 56.0f;
        constexpr float Gap = 6.0f;
        ImDrawList& draw = *ImGui::GetWindowDrawList();
        const ImU32 backgrounds[2] = {IM_COL32(118, 118, 118, 255), IM_COL32(20, 20, 24, 255)};
        const float encoded[3] = {ColorInputControls::EncodeSrgb(substance.albedo[0]), ColorInputControls::EncodeSrgb(substance.albedo[1]),
            ColorInputControls::EncodeSrgb(substance.albedo[2])};
        const bool additive = substance.appearance.blend == SubstanceBlend::Additive;
        char caption[96];
        std::snprintf(caption, sizeof(caption), "%s, %s", Substances::SpriteShapeName(substance.appearance.spriteShape),
            Substances::BlendName(substance.appearance.blend));
        const ImVec2 captionSize = ImGui::CalcTextSize(caption);
        const float width = (std::max)(Size * 2.0f + Gap, captionSize.x);
        draw.AddRectFilled(ImVec2(corner.x - 4.0f, corner.y - 4.0f), ImVec2(corner.x + width + 4.0f, corner.y + Size + captionSize.y + 8.0f),
            IM_COL32(24, 24, 28, 255), 3.0f);

        for(int square = 0; square < 2; ++square)
        {
            const ImVec2 origin(corner.x + square * (Size + Gap), corner.y);
            draw.AddRectFilled(origin, ImVec2(origin.x + Size, origin.y + Size), backgrounds[square]);
            const ImVec2 centre(origin.x + Size * 0.5f, origin.y + Size * 0.5f);
            const float radius = Size * 0.38f;

            // Rings from the outside in, each with the shape's coverage at that radius.
            for(int ring = 24; ring >= 1; --ring)
            {
                const float r = static_cast<float>(ring) / 24.0f;
                float coverage = 0.0f;

                switch(substance.appearance.spriteShape)
                {
                    case SubstanceSpriteShape::HardDisc: coverage = r < 0.85f ? 1.0f : (1.0f - r) / 0.15f; break;
                    case SubstanceSpriteShape::Flake: coverage = r < 0.6f ? 1.0f : (std::max)(0.0f, (1.0f - r) / 0.4f); break;
                    default: coverage = (1.0f - r * r) * (1.0f - r * r); break;
                }

                const float alpha = std::clamp(coverage, 0.0f, 1.0f);
                const int a = static_cast<int>(alpha * (additive ? 160.0f : 255.0f));
                draw.AddCircleFilled(centre, radius * r, IM_COL32(static_cast<int>(encoded[0] * 255.0f), static_cast<int>(encoded[1] * 255.0f),
                    static_cast<int>(encoded[2] * 255.0f), a), substance.appearance.spriteShape == SubstanceSpriteShape::Flake ? 6 : 0);
            }
        }

        draw.AddText(ImVec2(corner.x, corner.y + Size + 4.0f), IM_COL32(200, 200, 200, 255), caption);
    }

    // Matter MP3b (Josh's feedback #2): a substance that burns lives only while it is burning (a particle spawned below its ignition
    // temperature burns out at once: MatterUpdate.hlsl), so its preview spawns it this far above ignition.
    constexpr float BurningSpawnMargin = 300.0f;

    bool Burns(const SubstanceData& substance)
    {
        return (substance.features & SubstanceFeature::Combustion) != 0 && substance.ignitionTemperature > 0.0f;
    }
}

void SubstanceEditorPanel::DrawSwatch(const ImVec2& corner) const
{
    if(m_loaded)
    {
        Swatch(m_working, corner);
    }
}

float SubstanceEditorPanel::PreviewSpawnTemperature() const
{
    if(m_previewAutoSpawn)
    {
        return Burns(m_working) ? m_working.ignitionTemperature + BurningSpawnMargin : m_previewAirCelsius + 273.15f;
    }

    return m_previewSpawnCelsius + 273.15f;
}

SubstancePreviewRequest SubstanceEditorPanel::GetPreviewRequest() const
{
    SubstancePreviewRequest request;
    request.substance = m_working;
    request.rate = m_previewRate;
    request.radiusMinimum = m_previewRadiusMillimetres[0] * 1.0e-3f;
    request.radiusMaximum = m_previewRadiusMillimetres[1] * 1.0e-3f;
    request.speedMinimum = m_previewSpeed[0];
    request.speedMaximum = m_previewSpeed[1];
    request.spreadDegrees = m_previewSpreadDegrees;
    request.crosswind = m_previewCrosswind;
    request.spawnTemperature = PreviewSpawnTemperature();
    request.airTemperature = m_previewAirCelsius + 273.15f;
    request.paused = m_previewPaused;
    request.restartSerial = m_previewRestartSerial;
    return request;
}

// Matter MP3b: the studio view's emitter (1.2 m above the floor, pointing down), and why particles die at spawn when they do.
void SubstanceEditorPanel::DrawPreviewControls()
{
    if(!InspectorLayout::CollapsingHeader("Preview", ImGuiTreeNodeFlags_DefaultOpen))
    {
        return;
    }

    InspectorLayout::SliderFloat("Rate (/s)##MatterPreview", &m_previewRate, 1.0f, 10000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
    ImGui::SetItemTooltip("Particles the preview emitter spawns a second.");
    InspectorLayout::DragFloatRange2("Radius (mm)##MatterPreview", &m_previewRadiusMillimetres[0], &m_previewRadiusMillimetres[1], 0.01f,
        0.001f, 50.0f, "%.4g", "%.4g", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat);
    ImGui::SetItemTooltip("Each particle's radius, between these (log-uniform), as an emitter's Radius. Under the substance's\n"
        "\"Aerosol below, radius\" a particle becomes cloud (AIR mist) instead of a grain.");
    InspectorLayout::DragFloatRange2("Speed (m/s)##MatterPreview", &m_previewSpeed[0], &m_previewSpeed[1], 0.05f, 0.0f, 50.0f, "%.2f",
        "%.2f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SetItemTooltip("The launch speed, straight down within the spread.");
    InspectorLayout::SliderFloat("Spread (deg)##MatterPreview", &m_previewSpreadDegrees, 0.0f, 90.0f, "%.0f");
    InspectorLayout::SliderFloat("Crosswind (m/s)##MatterPreview", &m_previewCrosswind, 0.0f, 10.0f, "%.1f");
    ImGui::SetItemTooltip("A steady wind across the view. Particles with more drag (Shape, Drag factor) or less density drift further:\n"
        "this is where those settings show.");
    InspectorLayout::SliderFloat("Air (C)##MatterPreview", &m_previewAirCelsius, -40.0f, 60.0f, "%.0f");
    InspectorLayout::Checkbox("Auto spawn temperature##MatterPreview", &m_previewAutoSpawn);
    ImGui::SetItemTooltip("A burning substance spawns 300 K above its ignition temperature; anything else at the air's temperature.");

    if(m_previewAutoSpawn)
    {
        InspectorLayout::TextDisabled("Spawn at %.0f C (%.0f K)", static_cast<double>(PreviewSpawnTemperature() - 273.15f),
            static_cast<double>(PreviewSpawnTemperature()));
    }
    else
    {
        InspectorLayout::SliderFloat("Spawn (C)##MatterPreview", &m_previewSpawnCelsius, -100.0f, 3000.0f, "%.0f");
    }

    InspectorLayout::Checkbox("Pause##MatterPreview", &m_previewPaused);

    if(InspectorLayout::Button("Restart##MatterPreview"))
    {
        ++m_previewRestartSerial;
    }

    ImGui::SetItemTooltip("Clear the particles and start emitting again.");

    // Why particles may vanish as they spawn (Josh's feedback #2): a burning substance spawned below its ignition temperature.
    const float spawn = PreviewSpawnTemperature();

    if(Burns(m_working) && spawn < m_working.ignitionTemperature)
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f),
            "Below its ignition temperature (%.0f K) this substance\nburns out as it spawns: nothing is drawn.\nRaise Spawn above %.0f C, or use Auto.",
            static_cast<double>(m_working.ignitionTemperature), static_cast<double>(m_working.ignitionTemperature - 273.15f));
    }
    else if(Burns(m_working))
    {
        InspectorLayout::TextDisabled("Spawned burning (ignition %.0f K).", static_cast<double>(m_working.ignitionTemperature));
    }

    const bool liquid = PreviewLiquid(m_working);
    const float terminal = MatterReference::TerminalSpeed(m_previewRadiusMillimetres[1] * 1.0e-3f, (std::max)(m_working.density,
        Substances::MinimumDensity), static_cast<std::uint32_t>(m_working.shape), m_working.dragFactor, liquid, m_previewAirCelsius + 273.15f);
    InspectorLayout::TextDisabled("Still-air fall speed at the largest radius: %.3f m/s", static_cast<double>(terminal));
}

bool SubstanceEditorPanel::Load(const AssetRecord& record, const ProjectPaths& paths, std::string& error)
{
    m_path = paths.GetRoot() / record.relativePath;

    if(!Substances::LoadFromFile(m_path, m_saved, &error))
    {
        return false;
    }

    m_working = m_saved;
    m_loaded = true;
    m_status.clear();

    // MP3c: a substance that folds into mist previews as the cloud it makes (every particle under its aerosol size); setting the
    // Radius above that shows the coarse grains.
    if(m_working.foldDensityPerKg > 0.0f && m_working.aerosolRadius > 0.0f)
    {
        m_previewRadiusMillimetres[0] = (std::max)(0.04f * m_working.aerosolRadius * 1.0e3f, 0.001f);
        m_previewRadiusMillimetres[1] = 0.8f * m_working.aerosolRadius * 1.0e3f;
        m_previewRate = (std::max)(m_previewRate, 2000.0f);
    }

    return true;
}

void SubstanceEditorPanel::UpdateRecord(const AssetRecord& record, const ProjectPaths& paths)
{
    m_path = paths.GetRoot() / record.relativePath;
}

bool SubstanceEditorPanel::Save()
{
    if(!m_loaded)
    {
        return false;
    }

    std::string error;

    if(!Substances::Validate(m_working, &error))
    {
        m_status = "Not saved: " + error;
        return false;
    }

    if(!Substances::SaveToFile(m_working, m_path, &error))
    {
        m_status = "Not saved: " + error;
        return false;
    }

    m_saved = m_working;
    m_status = "Saved.";
    return true;
}

void SubstanceEditorPanel::Draw(const ProjectAssetRegistry&)
{
    InspectorLayout::Scope inspectorRows;

    if(!m_loaded)
    {
        InspectorLayout::TextDisabled("The substance could not be loaded.");
        return;
    }

    SubstanceData& s = m_working;
    ImGui::BeginDisabled(!HasUnsavedChanges());

    if(InspectorLayout::Button("Save"))
    {
        Save();
    }

    ImGui::SameLine();

    if(InspectorLayout::Button("Revert"))
    {
        Revert();
    }

    ImGui::EndDisabled();

    if(!m_status.empty())
    {
        ImGui::SameLine();
        InspectorLayout::TextDisabled("%s", m_status.c_str());
    }

    DrawPreviewControls();

    static const char* const ShapeLabels[] = {"Sphere", "Flake", "Fiber", "Plate"};
    static const char* const ResponseLabels[] = {"Bounce", "Slide", "Stick"};
    static const char* const ChannelLabels[] = {"None", "Grime", "Soot", "Dust", "Wet", "Snow", "Ice"};
    static const char* const BlendLabels[] = {"Blend", "Additive"};
    static const char* const SpriteLabels[] = {"Soft disc", "Hard disc", "Flake"};
    static const char* const StreakLabels[] = {"None", "Velocity"};

    if(InspectorLayout::CollapsingHeader("Features", ImGuiTreeNodeFlags_DefaultOpen))
    {
        // One switch a row, in the label column like every other property.
        for(std::uint32_t bit = 1; bit < SubstanceFeature::All; bit <<= 1)
        {
            // "phaseChange" (the saved name) shows as "Phase change"; the saved name stays the widget ID.
            const std::string name = Substances::FeatureName(bit);
            std::string label;
            for(const char c : name)
            {
                if(label.empty())
                {
                    label += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                }
                else if(std::isupper(static_cast<unsigned char>(c)))
                {
                    label += ' ';
                    label += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
                else
                {
                    label += c;
                }
            }

            label += "##" + name;
            Feature(s.features, bit, label.c_str());
        }

        InspectorLayout::TextDisabled("MP0 simulates drag, gravity, buoyancy and collisions; the other features arrive in later phases.");
    }

    // MP3c (Josh's feedback): "Body" said little; these are the particle's physical make-up.
    const bool physical = InspectorLayout::CollapsingHeader("Physical", ImGuiTreeNodeFlags_DefaultOpen);
    ImGui::SetItemTooltip("How heavy each particle is, how the air moves it, how long it lives and how it ranks when the pool is full.");

    if(physical)
    {
        InspectorLayout::DragFloat("Density (kg/m3)", &s.density, 5.0f, Substances::MinimumDensity, Substances::MaximumDensity, "%.1f",
            ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
        EnumCombo("Shape", s.shape, ShapeLabels);
        ImGui::SetItemTooltip("Aerodynamic only: how much the air slows the particle (flake 1.8x, fibre 1.4x, plate 2.2x a sphere's drag).\n"
            "It does not change the look (Appearance's sprite shape does). Try the preview's Crosswind to see it.");
        SliderInput::SliderFloat("Drag factor", &s.dragFactor, 0.05f, 20.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
        InspectorLayout::DragFloat("Lifetime (s)", &s.lifetime, 0.1f, 0.01f, Substances::MaximumLifetime, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        SliderInput::SliderFloat("Importance weight", &s.importanceWeight, 0.0f, 16.0f, "%.2f");
        SliderInput::SliderFloat("Lift threshold (m/s)", &s.liftThreshold, 0.0f, 50.0f, "%.2f");
    }

    if(InspectorLayout::CollapsingHeader("Thermal"))
    {
        InspectorLayout::DragFloat("Specific heat (J/kg K)", &s.specificHeat, 10.0f, 1.0f, 100000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
        InspectorLayout::DragFloat("Melting point (K)", &s.meltingPoint, 1.0f, 1.0f, 6000.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
        InspectorLayout::DragFloat("Boiling point (K)", &s.boilingPoint, 1.0f, 1.0f, 6000.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
        InspectorLayout::DragFloat("Latent heat of fusion (J/kg)", &s.latentHeatFusion, 1000.0f, 0.0f, 1.0e7f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
        InspectorLayout::DragFloat("Latent heat of vaporization (J/kg)", &s.latentHeatVaporization, 1000.0f, 0.0f, 1.0e7f, "%.0f",
            ImGuiSliderFlags_AlwaysClamp);
        SliderInput::SliderFloat("Emissivity", &s.emissivity, 0.0f, 1.0f, "%.2f");
        Reference("Frozen substance", s.frozenSubstance);
        Reference("Melted substance", s.meltedSubstance);
    }

    if(InspectorLayout::CollapsingHeader("Combustion"))
    {
        InspectorLayout::DragFloat("Ignition temperature (K)", &s.ignitionTemperature, 1.0f, 1.0f, 6000.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
        InspectorLayout::DragFloat("Burn rate (kg/s m2)", &s.burnRate, 0.001f, 0.0f, 100.0f, "%.4g",
            ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_NoRoundToFormat);
        Reference("Product substance", s.productSubstance);
        InspectorLayout::Checkbox("Can light", &s.canLight);
    }

    if(InspectorLayout::CollapsingHeader("Optics", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ColorInputControls::LinearColorEdit("Albedo (linear)", s.albedo.data());
        SliderInput::SliderFloat("Absorption", &s.absorption, 0.0f, 1.0f, "%.3f");
        SliderInput::SliderFloat("Refractive index", &s.refractiveIndex, 0.0f, 3.0f, "%.3f");
    }

    if(InspectorLayout::CollapsingHeader("Surface", ImGuiTreeNodeFlags_DefaultOpen))
    {
        EnumCombo("Response", s.response, ResponseLabels);
        SliderInput::SliderFloat("Restitution", &s.restitution, 0.0f, 1.0f, "%.2f");
        SliderInput::SliderFloat("Friction", &s.friction, 0.0f, 1.0f, "%.2f");
        EnumCombo("Deposit channel", s.depositChannel, ChannelLabels);
        InspectorLayout::DragFloat("Deposit per kg", &s.depositPerKg, 0.01f, 0.0f, 1.0e6f, "%.4g",
            ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_NoRoundToFormat);
        ImGui::SetItemTooltip("How much of the channel a deposit of 1 kg per square metre fills (1: full; wetness full is soaked). "
            "Needs the Surface feature. Deposits happen in Play only.");
        Reference("Impact decal", s.impactDecal);
        // MP4: the mark an impact leaves (at most 2 a frame per emitter, merged within 10 cm).
        InspectorLayout::DragFloat("Mark size (m)", &s.markSize, 0.005f, Substances::MinimumMarkSize, Substances::MaximumMarkSize, "%.3f",
            ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetItemTooltip("The impact decal's size across (each mark varies by a quarter either way).");
        InspectorLayout::DragFloat("Mark lifetime (s)", &s.markLifetime, 1.0f, 0.0f, Substances::MaximumLifetime, "%.0f",
            ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetItemTooltip("How long an impact mark lasts before it fades (0: until something removes it).");
        Reference("Impact sound", s.impactSound);
    }

    if(InspectorLayout::CollapsingHeader("Mist folding"))
    {
        ColorInputControls::LinearColorEdit("Fold mist color (linear)", s.foldMistColor.data());
        // MP6 feedback: values span 1 to 1e6, so a logarithmic drag with significant digits (no rounding to the shown digits).
        InspectorLayout::DragFloat("Fold density per kg", &s.foldDensityPerKg, 0.01f, 0.0f, 1.0e6f, "%.4g",
            ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_NoRoundToFormat);
        // MP3a (MD21): shown in micrometres; particles with a radius under this go into the AIR mist instead of becoming grains.
        // MP3c: a radius, as the emitter's Radius (which is shown in mm there).
        float aerosolMicrometres = s.aerosolRadius * 1.0e6f;

        if(InspectorLayout::DragFloat("Aerosol below, radius (um)", &aerosolMicrometres, 0.5f, 0.0f, SubstanceData::MaximumAerosolRadius * 1.0e6f,
            "%.1f", ImGuiSliderFlags_AlwaysClamp))
        {
            s.aerosolRadius = aerosolMicrometres * 1.0e-6f;
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Particles with a radius under this (the same measure as an emitter's Radius: 25 um here is 0.025 mm there)\n"
                "become AIR mist (a cloud) instead of grains, when the fold density is above 0. Needs AIR mist on in the scene.\n"
                "0: always grains.");
        }
    }

    if(InspectorLayout::CollapsingHeader("Appearance", ImGuiTreeNodeFlags_DefaultOpen))
    {
        SubstanceAppearance& a = s.appearance;
        EnumCombo("Sprite shape", a.spriteShape, SpriteLabels);
        EnumCombo("Blend", a.blend, BlendLabels);
        EnumCombo("Streak", a.streak, StreakLabels);
        SliderInput::SliderFloat("Draw scale", &a.drawScale, 0.01f, 100.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
        SliderInput::SliderFloat("Color variance", &a.colorVariance, 0.0f, 1.0f, "%.2f");
        InspectorLayout::Checkbox("Droplet lens", &a.lens);
        ImGui::SetItemTooltip("Near droplets (1 mm and larger, within 2 m) show the scene behind them refracted, like tiny ball lenses.");
        SliderInput::SliderFloat("Readability (non-physical)", &a.readability, 0.0f, 1.0f, "%.2f");
        ImGui::SetItemTooltip("0: physical. Particles smaller than the minimum on-screen size fade to keep their true brightness, so a "
            "distant drizzle or dust nearly vanishes. Raising it keeps that much opacity at least: readable at a distance, but brighter "
            "than physical.");
        SliderInput::SliderFloat("Background contrast (non-physical)", &a.backgroundContrast, 0.0f, 1.0f, "%.2f");
        ImGui::SetItemTooltip("0: physical. Raised, a particle over a background brighter than itself is drawn darker than it (at 1, "
            "at most 40% of the background's brightness), so sunlit rain still shows over a sunlit pale floor. Particles over darker "
            "backgrounds are unchanged.");
        SliderInput::SliderFloat("Glow brightness (non-physical)", &a.glowGain, 0.0f, SubstanceAppearance::MaximumGlowGain, "%.3g",
            ImGuiSliderFlags_Logarithmic);
        ImGui::SetItemTooltip("1: physical. Multiplies the glow of hot particles (embers, sparks) and the light they cast on their "
            "surroundings. Real embers are faint next to daylight; raise this so they read and light a sunlit room. 0: no glow.");
        Reference("Sprite texture", a.spriteTexture);
        int atlas[2] = {static_cast<int>(a.atlasColumns), static_cast<int>(a.atlasRows)};

        if(ImGui::DragInt2("Atlas columns, rows", atlas, 0.1f, 1, 8, "%d", ImGuiSliderFlags_AlwaysClamp))
        {
            a.atlasColumns = static_cast<std::uint32_t>(atlas[0]);
            a.atlasRows = static_cast<std::uint32_t>(atlas[1]);
        }

        InspectorLayout::TextDisabled("MP0 draws procedural sprites; the texture atlas is stored for a later phase.");
    }
}
