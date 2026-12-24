#include "Editor/Editor.h"
#include "Editor/ColorInputControls.h"
#include "Editor/InspectorNumericDrag.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Math/Math.h"
#include "Scene/SceneLighting.h"
#include <imgui.h>
#include <imgui_internal.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace
{
    // CS10/CS10c: the color input being edited (with Editor::m_lightColorDraft); one Light inspector at a time.
    ColorInput s_lightColorInputDraft;

    // Area lights (2026-12-23): the Area fields' drafts, refreshed with Editor::m_lightDragDrafts (one Light inspector at a time).
    struct AreaLightNumericField
    {
        const char* label;
        bool degrees = false;
        float speed = 0.01f;
        // 0 every shape, 1 Rectangle only, 2 Disk only.
        int shapes = 0;
        const char* tooltip = nullptr;
    };

    constexpr std::array<AreaLightNumericField, 12> kAreaLightFields{{
        {"Width (m)", false, 0.01f, 1, "The panel's size along the Light's local X axis. Resizing keeps the flux."},
        {"Height (m)", false, 0.01f, 1, "The panel's size along the Light's local Y axis. Resizing keeps the flux."},
        {"Diameter (m)", false, 0.01f, 2, "The disk's diameter. Resizing keeps the flux."},
        {"Spread (deg)", true, 0.5f, 0, "Narrows the emission like a softbox grid (180: a plain Lambertian panel). The flux is kept, so "
            "a narrow spread is brighter along the normal."},
        {"Barn Door Angle Right (deg)", true, 0.5f, 1, "The +X flap's angle from the panel normal (90: folded flat, no effect)."},
        {"Barn Door Angle Left (deg)", true, 0.5f, 1, "The -X flap's angle from the panel normal (90: folded flat, no effect)."},
        {"Barn Door Angle Top (deg)", true, 0.5f, 1, "The +Y flap's angle from the panel normal (90: folded flat, no effect)."},
        {"Barn Door Angle Bottom (deg)", true, 0.5f, 1, "The -Y flap's angle from the panel normal (90: folded flat, no effect)."},
        {"Barn Door Length Right (m)", false, 0.01f, 1, "The +X flap's length (0: no flap). Flaps block light; they are not seen."},
        {"Barn Door Length Left (m)", false, 0.01f, 1, "The -X flap's length (0: no flap). Flaps block light; they are not seen."},
        {"Barn Door Length Top (m)", false, 0.01f, 1, "The +Y flap's length (0: no flap). Flaps block light; they are not seen."},
        {"Barn Door Length Bottom (m)", false, 0.01f, 1, "The -Y flap's length (0: no flap). Flaps block light; they are not seen."},
    }};

    std::array<float, kAreaLightFields.size()> s_areaLightDrafts{};

    float& AreaLightFieldValue(LightComponent& light, size_t index)
    {
        switch(index)
        {
        case 0: return light.areaWidth;
        case 1: return light.areaHeight;
        case 2: return light.areaDiameter;
        case 3: return light.areaSpread;
        default: break;
        }

        return index < 8 ? light.barnDoorAngles[index - 4] : light.barnDoorLengths[index - 8];
    }

    float DisplayedAreaLightValue(const LightComponent& light, size_t index)
    {
        const float value = AreaLightFieldValue(const_cast<LightComponent&>(light), index);
        return kAreaLightFields[index].degrees ? ToDegrees(value) : value;
    }

    void RefreshAreaLightDrafts(const LightComponent& light)
    {
        for(size_t index = 0; index < kAreaLightFields.size(); ++index)
        {
            s_areaLightDrafts[index] = DisplayedAreaLightValue(light, index);
        }
    }
}

namespace
{
    struct LightNumericField
    {
        const char* label;
        float LightComponent::* member;
        bool degrees = false;
        float speed = 0.01f;
    };

    // Drag speeds only; ValidateLightComponent is the sole value contract. Order matches
    // Editor::m_lightDragDrafts. The intensity label names the unit of the light's type.
    constexpr std::array<LightNumericField, 6> kLightFields{{
        {"Luminous Flux (lm)", &LightComponent::intensity, false, 10.0f},
        {"Range (m)", &LightComponent::range, false, 0.1f},
        {"Inner Cone Angle (deg)", &LightComponent::innerConeAngle, true, 0.25f},
        {"Outer Cone Angle (deg)", &LightComponent::outerConeAngle, true, 0.25f},
        {"Angular Radius (deg)", &LightComponent::angularRadius, true, 0.01f},
        {"Source Radius (m)", &LightComponent::sourceRadius, false, 0.001f}
    }};

    constexpr size_t kIntensityField = 0;
    constexpr size_t kRangeField = 1;
    constexpr size_t kAngularRadiusField = 4;
    constexpr size_t kSourceRadiusField = 5;

    const char* LightFieldLabel(LightType type, size_t fieldIndex)
    {
        return fieldIndex == kIntensityField && type == LightType::Directional ? "Illuminance (lux)" :
            kLightFields[fieldIndex].label;
    }

    float DisplayedLightValue(const LightComponent& light, const LightNumericField& field)
    {
        const float value = light.*field.member;
        return field.degrees ? ToDegrees(value) : value;
    }

    bool IsFieldShown(LightType type, size_t fieldIndex)
    {
        if(fieldIndex == kIntensityField)
        {
            return true;
        }

        if(fieldIndex == kRangeField)
        {
            return type != LightType::Directional;
        }

        if(fieldIndex == kAngularRadiusField) return type == LightType::Directional;
        // Area lights: the panel's own size replaces the source radius.
        if(fieldIndex == kSourceRadiusField) return type != LightType::Directional && type != LightType::Area;
        return type == LightType::Spot;
    }
}

void Editor::DismissLightManagementPopup()
{
    if(m_lightManagementPopup)
    {
        CloseComponentPopup(m_lightManagementPopup->popupID);
    }

    m_lightManagementPopup.reset();
}

void Editor::ValidateLightManagementPopup(IDemoScene& scene)
{
    if(!m_lightManagementPopup)
    {
        return;
    }

    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    SceneObjectDocument object;

    if(!ComponentPopupMatches(scene, *m_lightManagementPopup) || !owner ||
        !owner->CaptureLightInspection(m_lightManagementPopup->selection.objectID, object) || !object.light)
    {
        DismissLightManagementPopup();
    }
}

bool Editor::CommitObjectLight(IDemoScene& scene, const SceneObjectMetadata& selection,
    const std::optional<LightComponent>& before, const std::optional<LightComponent>& after)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession ||
        !RenameSessionMatches(scene, *m_historySession) || HasPendingSceneHistoryOperation() ||
        m_sceneOperationPending || HasBlockingObjectCreation())
    {
        m_lightEditStatus = "Light authoring requires a stopped scene without pending edits.";
        return false;
    }

    const auto current = ResolveComponentEditTarget(scene);

    if(!current || current->objectID != selection.objectID || current->sceneID != selection.sceneID ||
        current->runtimeIdentity != selection.runtimeIdentity || current->structureRevision != selection.structureRevision ||
        current->runtimeIndex != selection.runtimeIndex)
    {
        m_lightEditStatus = "Light inspection target is stale or blocked.";
        return false;
    }

    // The complete replacement is validated; the authored value is never clamped or partially changed.
    if(after && !ValidateLightComponent(*after, &m_lightEditStatus))
    {
        m_lightEditStatus += " The authored value was preserved.";
        return false;
    }

    if(before == after)
    {
        // Still checks staleness, but a no-op never records history or dirties the scene.
        return owner->SetObjectLight(selection, before, after, &m_lightEditStatus);
    }

    try
    {
        auto command = MakeComponentChange({{selection.objectID, before, after}});
        const size_t bytes = ComponentChangePayloadBytes(*command);

        if(bytes > kSceneHistoryPayloadBytes)
        {
            m_lightEditStatus = "Light edit exceeds the scene history payload limit.";
            return false;
        }

        SceneHistoryEntry entry{std::move(command), m_historyEpoch, bytes};
        // Reserve before mutation; appending the accepted command is noexcept.
        m_sceneHistory.reserve(kSceneHistoryCapacity);

        if(!owner->SetObjectLight(selection, before, after, &m_lightEditStatus))
        {
            return false;
        }

        AppendSceneHistoryEntry(std::move(entry));
        m_lightInspection.reset();
        ++m_lightControlsRevision;
        m_lightEditStatus.clear();
        return true;
    }
    catch(const std::exception& exception)
    {
        m_lightEditStatus = exception.what();
        return false;
    }
}

void Editor::DrawObjectLightControls(IDemoScene& scene)
{
    ValidateLightManagementPopup(scene);
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!owner)
    {
        return;
    }

    std::optional<SceneObjectMetadata> selection(std::in_place);
    SceneObjectDocument object;

    if(!InspectSelection(*owner, *selection, object))
    {
        return;
    }

    const bool changedTarget = !m_lightInspection || m_lightInspectionEpoch != m_historyEpoch ||
        m_lightInspection->objectID != selection->objectID ||
        m_lightInspection->runtimeIdentity != selection->runtimeIdentity ||
        m_lightInspection->structureRevision != selection->structureRevision;
    const bool blocked = !ResolveComponentEditTarget(scene, *selection);

    // Any owner, session, history or value change discards drafts (including an unfinished
    // color gesture) and retires widget IDs.
    if(changedTarget || m_lightInspectedValue != object.light || blocked)
    {
        ++m_lightControlsRevision;
        m_lightInspection = selection;
        m_lightInspectionEpoch = m_historyEpoch;
        m_lightInspectedValue = object.light;
        m_lightColorGestureActive = false;

        if(changedTarget)
        {
            m_lightEditStatus.clear();
        }

        if(object.light)
        {
            for(size_t index = 0; index < kLightFields.size(); ++index)
            {
                m_lightDragDrafts[index] = DisplayedLightValue(*object.light, kLightFields[index]);
            }

            m_lightColorDraft = object.light->color;
            s_lightColorInputDraft = object.light->colorInput;
            RefreshAreaLightDrafts(*object.light);
        }
    }

    if(!object.light)
    {
        m_lightDragDrafts.fill(0.0f);

        if(!m_lightEditStatus.empty())
        {
            ImGui::TextWrapped("%s", m_lightEditStatus.c_str());
        }

        return;
    }

    ImGui::PushID(static_cast<int>(m_historyEpoch));
    ImGui::PushID(selection->objectID.c_str());
    ImGui::PushID("Light");
    ImGui::Separator();
    ImGui::TextUnformatted("Light");
    ImGui::SameLine();
    ImGui::BeginDisabled(blocked);

    if(ImGui::SmallButton("..."))
    {
        m_lightManagementPopup = ComponentPopupTarget{
            *m_historySession, *selection, m_historyEpoch, ImGui::GetID("LightManagement")};
        ImGui::OpenPopup("LightManagement");
    }

    ImGui::EndDisabled();
    bool removed = false;

    if(ImGui::BeginPopup("LightManagement"))
    {
        ValidateLightManagementPopup(scene);
        ImGui::PushItemFlag(ImGuiItemFlags_AutoClosePopups, false);

        if(m_lightManagementPopup && ImGui::MenuItem("Remove Component"))
        {
            ValidateLightManagementPopup(scene);
            const auto current = ResolveComponentEditTarget(scene);
            SceneObjectDocument latest;

            // Only the Light is removed; Transform and every other component are preserved.
            if(m_lightManagementPopup && current && owner->CaptureLightInspection(current->objectID, latest) &&
                latest.light && CommitObjectLight(scene, *current, latest.light, std::nullopt))
            {
                DismissLightManagementPopup();
                m_lightDragDrafts.fill(0.0f);
                removed = true;
            }
        }

        ImGui::PopItemFlag();
        ImGui::EndPopup();
    }

    if(removed)
    {
        ImGui::PopID();
        ImGui::PopID();
        ImGui::PopID();
        return;
    }

    // New numeric IDs prevent a disappearing edit from committing into another component instance.
    ImGui::PushID(static_cast<int>(m_lightControlsRevision));
    ImGui::BeginDisabled(blocked);
    const LightComponent light = *object.light;
    bool enabled = light.enabled;

    // A disabled Light stays authored and editable; it only stops contributing illumination.
    if(ImGui::Checkbox("Enabled", &enabled) && !blocked)
    {
        auto edited = light;
        edited.enabled = enabled;
        CommitObjectLight(scene, *selection, object.light, edited);
    }

    // One history entry per type change; every other field is kept for a later switch back.
    const char* typeNames[] = {"Point", "Spot", "Directional", "Area"};
    int typeIndex = static_cast<int>(light.type);

    if(ImGui::Combo("Type", &typeIndex, typeNames, IM_ARRAYSIZE(typeNames)) && !blocked &&
        typeIndex != static_cast<int>(light.type))
    {
        auto edited = light;
        edited.type = static_cast<LightType>(typeIndex);
        CommitObjectLight(scene, *selection, object.light, edited);
    }

    // The widget edits a draft live; the authored color changes once, when the gesture ends
    // (no item active), so a drag or picker session is a single history entry.
    float colorValues[3] = {m_lightColorDraft.x, m_lightColorDraft.y, m_lightColorDraft.z};
    const ImGuiColorEditFlags colorFlags = ImGuiColorEditFlags_Float | ImGuiColorEditFlags_NoAlpha;

    // Every type's color is a [0, 1] tint; the photometric intensity alone sets brightness. CS10/CS10c: the color may be
    // entered as sRGB, Display P3, Rec.2020, Kelvin or Wavelength, with a purity on top.
    ColorInputControls::Options colorOptions;
    colorOptions.kelvin = true;
    colorOptions.srgbFlags = colorFlags;
    ColorInput colorInput = s_lightColorInputDraft;
    ColorInputControls::Result colorEdit = ColorInputControls::ModeCombo("Color input", colorValues, colorInput, colorOptions);
    colorEdit |= ColorInputControls::ColorWidget("Color", colorValues, colorInput, colorOptions);
    colorEdit |= ColorInputControls::PuritySlider("Purity", colorInput);

    if(colorEdit.changed && !blocked)
    {
        m_lightColorDraft = {colorValues[0], colorValues[1], colorValues[2]};
        s_lightColorInputDraft = colorInput;
        m_lightColorGestureActive = true;
    }

    if(m_lightColorGestureActive && !ImGui::IsAnyItemActive())
    {
        m_lightColorGestureActive = false;
        auto edited = light;
        edited.color = m_lightColorDraft;
        edited.colorInput = s_lightColorInputDraft;

        if(!CommitObjectLight(scene, *selection, object.light, edited))
        {
            m_lightColorDraft = light.color;
            s_lightColorInputDraft = light.colorInput;
        }
    }

    if(light.type != LightType::Directional)
    {
        bool rangeAttenuation = light.rangeAttenuation;

        if(ImGui::Checkbox("Range Attenuation", &rangeAttenuation) && !blocked)
        {
            auto edited = light;
            edited.rangeAttenuation = rangeAttenuation;
            CommitObjectLight(scene, *selection, object.light, edited);
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("On: fade smoothly to zero approaching the range. Off: full inverse-square light up to a "
                "hard cutoff at the range.");
        }
    }

    if(light.type == LightType::Directional)
    {
        bool affectsAtmosphere = light.affectsAtmosphere;

        if(ImGui::Checkbox("Affect Physically Based Sky", &affectsAtmosphere) && !blocked)
        {
            auto edited = light;
            edited.affectsAtmosphere = affectsAtmosphere;
            CommitObjectLight(scene, *selection, object.light, edited);
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("With a physically based sky: on, the illuminance is above the atmosphere, which attenuates and "
                "tints the sun on its way down and is lit by it (the scene sun only). Off: the illuminance is at the ground "
                "and the sky is not lit by this light.");
        }
    }

    for(size_t index = 0; index < kLightFields.size(); ++index)
    {
        if(!IsFieldShown(light.type, index))
        {
            continue;
        }

        const auto& field = kLightFields[index];
        float& draft = m_lightDragDrafts[index];
        // Unbounded drafts: authoritative validation rejects invalid values without clamping.
        const InspectorDragSpec drag{field.speed};
        const auto result = InspectorDragFloatTransformWidth(LightFieldLabel(light.type, index), draft, drag);

        if(result == InspectorDragResult::Committed && !blocked)
        {
            if(!std::isfinite(draft))
            {
                m_lightEditStatus = "Enter a complete finite number; authored value was preserved.";
            }
            else
            {
                auto edited = light;
                edited.*field.member = field.degrees ? ToRadians(draft) : draft;
                CommitObjectLight(scene, *selection, object.light, edited);
            }
        }

        if(result == InspectorDragResult::Committed || result == InspectorDragResult::Cancelled)
        {
            draft = DisplayedLightValue(light, field);
        }
    }

    // Area lights (2026-12-23): the shape, its size, two-sided, spread, barn doors and source texture.
    if(light.type == LightType::Area)
    {
        const char* shapeNames[] = {"Rectangle", "Disk"};
        int shapeIndex = static_cast<int>(light.areaShape);

        if(ImGui::Combo("Shape", &shapeIndex, shapeNames, IM_ARRAYSIZE(shapeNames)) && !blocked &&
            shapeIndex != static_cast<int>(light.areaShape))
        {
            auto edited = light;
            edited.areaShape = static_cast<AreaLightShape>(shapeIndex);
            CommitObjectLight(scene, *selection, object.light, edited);
        }

        bool twoSided = light.areaTwoSided;

        if(ImGui::Checkbox("Two Sided", &twoSided) && !blocked)
        {
            auto edited = light;
            edited.areaTwoSided = twoSided;
            CommitObjectLight(scene, *selection, object.light, edited);
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Off: only the front (+Z) face emits; the back is black. On: both faces emit, sharing the flux.");
        }

        const bool disk = light.areaShape == AreaLightShape::Disk;

        for(size_t index = 0; index < kAreaLightFields.size(); ++index)
        {
            const AreaLightNumericField& field = kAreaLightFields[index];

            if((field.shapes == 1 && disk) || (field.shapes == 2 && !disk))
            {
                continue;
            }

            if(index == 4)
            {
                ImGui::TextDisabled("Barn Doors");
            }

            float& draft = s_areaLightDrafts[index];
            const InspectorDragSpec drag{field.speed};
            const auto result = InspectorDragFloatTransformWidth(field.label, draft, drag);

            if(ImGui::IsItemHovered() && field.tooltip)
            {
                ImGui::SetTooltip("%s", field.tooltip);
            }

            if(result == InspectorDragResult::Committed && !blocked)
            {
                if(!std::isfinite(draft))
                {
                    m_lightEditStatus = "Enter a complete finite number; authored value was preserved.";
                }
                else
                {
                    auto edited = light;
                    AreaLightFieldValue(edited, index) = field.degrees ? ToRadians(draft) : draft;
                    CommitObjectLight(scene, *selection, object.light, edited);
                }
            }

            if(result == InspectorDragResult::Committed || result == InspectorDragResult::Cancelled)
            {
                draft = DisplayedAreaLightValue(light, index);
            }
        }

        // AL6: a project-relative image (Radiance .hdr, PNG, JPEG, TGA or BMP), as the lens dirt texture.
        char textureBuffer[1024] = {};
        std::snprintf(textureBuffer, sizeof(textureBuffer), "%s", light.areaSourceTexture.c_str());
        ImGui::InputText("Source Texture", textureBuffer, sizeof(textureBuffer));

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("An image over the panel, relative to the project folder (for example Textures/Softbox.hdr). It is\n"
                "normalized by its average luminance, so it changes the panel's look and color but not its flux.");
        }

        if(ImGui::IsItemDeactivatedAfterEdit() && !blocked && light.areaSourceTexture != textureBuffer)
        {
            auto edited = light;
            edited.areaSourceTexture = textureBuffer;
            CommitObjectLight(scene, *selection, object.light, edited);
        }

        if(!light.areaSourceTexture.empty())
        {
            ImGui::SameLine();

            if(ImGui::SmallButton("X##AreaTextureClear") && !blocked)
            {
                auto edited = light;
                edited.areaSourceTexture.clear();
                CommitObjectLight(scene, *selection, object.light, edited);
            }
        }

        // AL3: the luminance the flux gives this panel, read-only.
        const float faces = light.areaTwoSided ? 2.0f : 1.0f;
        const double luminance = double(light.intensity) / (3.14159265358979 * double((std::max)(light.AreaFaceArea(), 1.0e-12f)) * faces);
        ImGui::TextDisabled("Luminance: %.4g nits", luminance);
    }

    ImGui::EndDisabled();

    // Explain the renderer's actual treatment, so shadow ownership is never silent.
    if(light.type == LightType::Directional)
    {
        const auto shadowOwner = owner->m_runtime->FindShadowOwner();

        if(!light.enabled)
        {
            ImGui::TextDisabled("Disabled: contributes no light.");
        }
        else if(shadowOwner && shadowOwner->id == selection->objectID)
        {
            ImGui::TextDisabled("Scene sun: ray-traced shadows and RTGI bounce.");
        }
        else
        {
            ImGui::TextDisabled("Unshadowed: an earlier Directional Light owns shadows.");
        }
    }
    else if(light.type == LightType::Area)
    {
        ImGui::TextDisabled("Ray-traced soft shadows; seen by the camera, mirrors and glass.");
    }
    else
    {
        ImGui::TextDisabled("Unshadowed direct light; visibility-tested RTGI bounce.");
    }

    if(!m_lightEditStatus.empty())
    {
        ImGui::TextWrapped("%s", m_lightEditStatus.c_str());
    }

    ImGui::PopID();
    ImGui::PopID();
    ImGui::PopID();
    ImGui::PopID();
}
