// Asset editor tabs AE5: the mesh import settings fields, moved verbatim from AssetBrowser's Import Units dialog.
#include "MeshImportUnitsEditor.h"
#include "Editor/InspectorLayout.h"

#include "Editor/InspectorNumericDrag.h"
#include "Editor/SliderInput.h"
#include "assets/MeshWind.h"

#include "imgui.h"

void DrawMeshImportUnitsFields(MeshImportUnits& draft, float& manualScale)
{
    int mode = static_cast<int>(draft.mode);

    if(InspectorLayout::Combo("Import policy", &mode, "Legacy\0File Units\0Manual Scale\0"))
    {
        draft.mode = static_cast<MeshImportUnitMode>(mode);
    }

    if(draft.mode == MeshImportUnitMode::Manual)
    {
        InspectorDragFloats("Metres multiplier", &manualScale, 1, InspectorDragSpec{});
    }

    int vertexColors = static_cast<int>(draft.vertexColors);

    if(InspectorLayout::Combo("Vertex colors", &vertexColors, "Auto\0Ignore\0"))
    {
        draft.vertexColors = static_cast<MeshVertexColorImport>(vertexColors);
    }

    if(draft.vertexColors == MeshVertexColorImport::Auto)
    {
        int vertexColorSpace = static_cast<int>(draft.vertexColorSpace);

        if(InspectorLayout::Combo("Source colors are", &vertexColorSpace, "sRGB\0Linear\0"))
        {
            draft.vertexColorSpace = static_cast<MeshVertexColorSpace>(vertexColorSpace);
        }
    }

    int levels = static_cast<int>(draft.levels);

    if(InspectorLayout::Combo("Levels of detail", &levels, "Auto\0Standard\0Foliage\0Off\0"))
    {
        draft.levels = static_cast<MeshLevelMode>(levels);
    }

    if(draft.levels != MeshLevelMode::Off)
    {
        SliderInput::SliderFloat("LOD bias", &draft.levelBias, -MeshImportUnits::MaximumLevelBias,
            MeshImportUnits::MaximumLevelBias, "%.1f", ImGuiSliderFlags_AlwaysClamp);

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("+1 switches this mesh to coarser levels at half the distance, -1 at twice the distance.");
        }
    }

    // Foliage wind: the profile, the plant's kind and their options are import inputs (the import analyses the bend data for
    // the profile). One list: Auto, Off, the foliage kinds, cloth, hanging and custom foliage.
    MeshWindParameters& wind = draft.wind;
    int windChoice = wind.profile == MeshWindProfile::Auto ? 0 : wind.profile == MeshWindProfile::None ? 1 :
        wind.profile == MeshWindProfile::ClothRipple ? 6 : wind.profile == MeshWindProfile::Hanging ? 7 :
        wind.kind == MeshWindKind::Custom ? 8 : 1 + static_cast<int>(wind.kind);

    if(InspectorLayout::Combo("Wind", &windChoice, "Auto\0Off\0Tree\0Conifer\0Bush\0Grass\0Cloth ripple\0Hanging\0Custom foliage\0"))
    {
        switch(windChoice)
        {
        case 0:
            wind.profile = MeshWindProfile::Auto;
            break;
        case 1:
            wind.profile = MeshWindProfile::None;
            break;
        case 6:
            wind.profile = MeshWindProfile::ClothRipple;
            break;
        case 7:
            wind.profile = MeshWindProfile::Hanging;
            break;
        case 8:
            wind.profile = MeshWindProfile::Foliage;
            wind.kind = MeshWindKind::Custom;
            break;
        default:
            wind.profile = MeshWindProfile::Foliage;
            wind = MeshWind::Preset(wind, static_cast<MeshWindKind>(windChoice - 1));
            break;
        }
    }

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Auto: a mesh detected as foliage (leaves) gets the kind its size and shape suggest; others stay still.\n"
            "Tree, Conifer, Bush, Grass: sways about its root, branches bob, leaves flutter, as that kind does.\n"
            "Cloth ripple: an awning, flag or banner fixed along one side ripples towards its free side.\n"
            "Hanging: a sign or lamp swings about its top without deforming.\n"
            "Custom foliage: your own stiffness and strengths.");
    }

    if(wind.profile != MeshWindProfile::None && wind.profile != MeshWindProfile::Auto)
    {
        if(draft.wind.profile == MeshWindProfile::ClothRipple)
        {
            int anchor = static_cast<int>(draft.wind.anchor);

            if(InspectorLayout::Combo("Fixed side", &anchor, "Top\0Back (-Z)\0Front (+Z)\0Left (-X)\0Right (+X)\0"))
            {
                draft.wind.anchor = static_cast<MeshWindAnchor>(anchor);
            }
        }

        if(SliderInput::SliderFloat("Wind stiffness", &draft.wind.stiffness, MeshWindParameters::MinimumStiffness,
            MeshWindParameters::MaximumStiffness, "%.2f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic) &&
            wind.profile == MeshWindProfile::Foliage)
        {
            wind.kind = MeshWindKind::Custom;
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("2 bends half as far and sways a little faster; 0.5 bends twice as far.");
        }

        if(wind.profile == MeshWindProfile::Foliage)
        {
            // A changed strength makes the kind Custom (its values are no longer the preset's).
            const auto strength = [&](const char* label, float& value, const char* tip)
            {
                if(SliderInput::SliderFloat(label, &value, 0.0f, MeshWindParameters::MaximumStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp))
                {
                    value = MeshWind::SnapStrength(value);
                    wind.kind = MeshWindKind::Custom;
                }

                if(ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("%s", tip);
                }
            };

            strength("Bend", wind.bend, "How far the whole plant leans and sways (1 = a tree's).");
            strength("Branches", wind.branches, "How much the branches bob (0 = none, as grass).");
            strength("Flutter", wind.flutter, "How much the leaves flutter.");
            InspectorLayout::Checkbox("Bend data from vertex colors", &draft.wind.fromVertexColors);

            if(ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Use painted vertex colors instead of the shape analysis: R branch bend, G leaf flutter, "
                    "B phase.");
            }
        }
    }
}
