#include "Editor/Editor.h"
#include "Editor/InspectorLayout.h"
#include "Editor/SliderInput.h"
#include "Editor/PostProcessControls.h"
#include "Editor/SteamAudioSettingsStatus.h"
#include "Debug/DebugUI.h"
#include "Debug/LightingModeTransitionPresentation.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Engine/RenderingConfigurationResolver.h"
#include "Engine/RenderingOverrides.h"
#include "assets/ProjectAssetDiscovery.h"
#include "assets/ProjectMeshDiskCache.h"
#include "assets/TextureImportSettings.h"
#include "imgui.h"

#include <algorithm>
#include <array>
#include <system_error>

namespace
{
    // Bounds the listing of a very large Scenes tree; selection still validates any listed scene.
    constexpr std::size_t kMaximumListedScenes = 2048;

    std::string PathText(const std::filesystem::path& path)
    {
        const auto text = path.generic_u8string();
        return std::string(text.begin(), text.end());
    }

    bool IsSceneFile(const std::filesystem::path& path)
    {
        const auto extension = path.extension().native();
        return CompareStringOrdinal(extension.c_str(), -1, L".scene", -1, TRUE) == CSTR_EQUAL;
    }

    // The active editable scene when it has been saved to a file; null otherwise.
    const FileBackedDemoScene* SavedActiveScene(const IDemoScene& demoScene)
    {
        const auto* scene = dynamic_cast<const FileBackedDemoScene*>(&demoScene);

        if(!scene || scene->IsArchiveActivation() || scene->IsUnsaved())
        {
            return nullptr;
        }

        return scene;
    }

    // PS.3 draft controls: each edits the draft value in place and returns whether it changed. The combo index is
    // the enum value; every project enum lists its choices in display order.
    template<typename Enum, std::size_t Count>
    bool DraftCombo(const char* label, Enum& value, const char* const (&items)[Count])
    {
        int selection = static_cast<int>(value);

        if(!InspectorLayout::Combo(label, &selection, items, static_cast<int>(Count)))
        {
            return false;
        }

        value = static_cast<Enum>(selection);
        return true;
    }

    bool DraftSliderUInt(const char* label, std::uint32_t& value, std::uint32_t minimum, std::uint32_t maximum,
        ImGuiSliderFlags flags = 0)
    {
        return SliderInput::SliderScalar(label, ImGuiDataType_U32, &value, &minimum, &maximum, "%u",
            flags | ImGuiSliderFlags_AlwaysClamp);
    }

    bool DraftSliderFloat(const char* label, float& value, float minimum, float maximum, const char* format,
        ImGuiSliderFlags flags = 0)
    {
        return SliderInput::SliderFloat(label, &value, minimum, maximum, format, flags | ImGuiSliderFlags_AlwaysClamp);
    }

    void Tooltip(const char* text)
    {
        if(ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
        {
            ImGui::SetTooltip("%s", text);
        }
    }

    // A Debug panel session override of this setting; the saved value shown here is not what renders.
    void SessionOverrideNote(const DebugUI& debugUI, RenderingOverrideField field)
    {
        if(!IsOverridden(debugUI.GetRenderingOverrides(), field))
        {
            return;
        }

        ImGui::SameLine();
        InspectorLayout::TextDisabled("(session override)");
        Tooltip("The Debug panel overrides this setting for this session, so the renderer uses its value instead. "
            "Saving a different value here clears that override.");
    }

    // NVIDIA Reflex Low Latency's dropdown. While DLSS Frame Generation is requested, Reflex runs at On (NVIDIA requires it
    // and forbids turning it off meanwhile), so the dropdown shows On, disabled; the saved choice stays for when it is off.
    void DrawReflexSetting(const DebugUI& debugUI, RenderingSettings& draft)
    {
        const char* reflexModes[] = {"Off", "On", "On + Boost"};
        constexpr const char* label = "NVIDIA Reflex Low Latency";

        if(IsFrameGenerationRequested(draft))
        {
            ProjectReflexMode required = ProjectReflexMode::On;
            ImGui::BeginDisabled();
            DraftCombo(label, required, reflexModes);
            ImGui::EndDisabled();
            Tooltip("DLSS Frame Generation requires NVIDIA Reflex, so it stays On while Frame Generation is on.\n"
                "The saved choice applies again when Frame Generation is off.");
            ImGui::SameLine();
            InspectorLayout::TextDisabled("(set by Frame Generation)");
        }
        else
        {
            DraftCombo(label, draft.latency.reflex, reflexModes);
            Tooltip("NVIDIA Reflex reduces system latency and increases PC responsiveness, in the Editor and in built games.\n"
                "On + Boost also keeps the GPU at its maximum clocks: slightly lower latency in CPU-bound frames, at a slightly\n"
                "lower frame rate and higher GPU power.");
        }

        const ReflexAvailability availability = debugUI.GetReflexStatus().availability;
        const bool unavailableHere = availability == ReflexAvailability::NotCompiled ||
            availability == ReflexAvailability::NvapiUnavailable || availability == ReflexAvailability::Unsupported;

        if(unavailableHere)
        {
            ImGui::PushTextWrapPos(0.0f);
            InspectorLayout::TextDisabled("Not available on this PC: %s. Built games use the saved mode wherever Reflex is supported.",
                ReflexAvailabilityName(availability));
            ImGui::PopTextWrapPos();
        }
    }

    const char* PsrChainName(std::uint32_t chain)
    {
        if(chain >= 2u)
        {
            return "two-bounce";
        }

        return chain == 1u ? "single-bounce" : "off";
    }

    // The Lighting Mode list: one Path Tracing entry, the hybrid (2026-12-02). Older projects' saved estimator is kept in
    // the file and ignored.
    enum class LightingModeChoice
    {
        Legacy,
        ReferencePathTracer,
        PathTracing
    };

    LightingModeChoice GetLightingModeChoice(const RenderingSettings& rendering)
    {
        if(rendering.lightingMode == ProjectLightingMode::Legacy)
        {
            return LightingModeChoice::Legacy;
        }

        if(rendering.lightingMode == ProjectLightingMode::ReferencePathTracer)
        {
            return LightingModeChoice::ReferencePathTracer;
        }

        return LightingModeChoice::PathTracing;
    }

    void ApplyLightingModeChoice(LightingModeChoice choice, RenderingSettings& rendering)
    {
        switch(choice)
        {
        case LightingModeChoice::Legacy:
            rendering.lightingMode = ProjectLightingMode::Legacy;
            break;
        case LightingModeChoice::ReferencePathTracer:
            rendering.lightingMode = ProjectLightingMode::ReferencePathTracer;
            break;
        case LightingModeChoice::PathTracing:
            rendering.lightingMode = ProjectLightingMode::PathTracing;
            break;
        }
    }
}

void Editor::OnStartupSceneChanged(bool succeeded, std::string message)
{
    m_projectSettingsMessage = std::move(message);
    m_projectSettingsMessageIsError = !succeeded;
}

void Editor::ListStartupSceneCandidates()
{
    m_startupSceneCandidates.clear();
    m_startupSceneCandidatesListed = true;

    if(!m_activeProject)
    {
        return;
    }

    // File names only: scene documents are validated when one is chosen, not while listing. Assets in any folder: scenes
    // anywhere in the project outside the Engine's reserved folders (links not followed; containment is checked again on
    // selection).
    const auto& root = m_activeProject->GetPaths().GetRoot();

    for(const auto& relative : ProjectAssetDiscovery::WalkProject(root))
    {
        if(m_startupSceneCandidates.size() >= kMaximumListedScenes)
        {
            break;
        }

        if(IsSceneFile(relative))
        {
            m_startupSceneCandidates.push_back(root / relative);
        }
    }

    std::sort(m_startupSceneCandidates.begin(), m_startupSceneCandidates.end());
}

void Editor::OpenProjectSettings()
{
    m_showProjectSettings = true;
    m_startupSceneCandidatesListed = false;

    // Reopening keeps an unsaved draft; otherwise the draft starts from the saved settings.
    if(!m_projectSettingsDraft && m_activeProject)
    {
        m_projectSettingsDraft = m_activeProject->GetProjectSettings().settings;
    }
}

bool Editor::HasUnsavedProjectSettings() const
{
    return m_projectSettingsDraft && m_activeProject &&
        !(*m_projectSettingsDraft == m_activeProject->GetProjectSettings().settings);
}

void Editor::CloseProjectSettings()
{
    m_showProjectSettings = false;
    m_projectSettingsDraft.reset();
    m_projectSettingsCloseAction = ProjectSettingsCloseAction::None;
    m_projectSettingsCorrections.clear();
    m_renderingSettingsMessage.clear();
}

std::string Editor::ProjectSettingsSaveBlocker() const
{
    if(!m_activeProject)
    {
        return "No project is open.";
    }

    if(!m_activeProject->GetManifest())
    {
        return "This project has no .engineproj manifest, so its settings cannot be saved.";
    }

    if(!m_projectOwnershipMessage.empty())
    {
        return "Project ownership could not be verified; project changes are disabled.";
    }

    const LoadedProjectSettings& loaded = m_activeProject->GetProjectSettings();

    if(loaded.status == PersonalSettingsFile::Status::UnsupportedVersion)
    {
        return "ProjectSettings.json was written by a newer Engine version and is read-only here.";
    }

    if(loaded.IsReadOnly())
    {
        return "ProjectSettings.json could not be read, so it is read-only for this session.";
    }

    if(m_physicsState != PhysicsState::Stopped)
    {
        return "Stop Physics Simulation to change project settings.";
    }

    if(m_gameState != GameState::Editing)
    {
        return "Stop Game Play to change project settings.";
    }

    if(m_projectSettingsSavePending)
    {
        return "Saving...";
    }

    return {};
}

void Editor::RequestProjectSettingsSave(ProjectSettingsCloseAction closeAfterSave)
{
    if(!m_projectSettingsDraft || !ProjectSettingsSaveBlocker().empty())
    {
        return;
    }

    // The same validation the save applies, done first so its corrections can be reported.
    ProjectSettings validated = *m_projectSettingsDraft;
    m_projectSettingsCorrections.clear();
    ValidateProjectSettings(validated, &m_projectSettingsCorrections);

    m_projectSettingsSaveRequest = std::move(validated);
    m_projectSettingsSavePending = true;
    m_projectSettingsCloseAfterSave = closeAfterSave;
    m_renderingSettingsMessage.clear();
}

void Editor::OnProjectSettingsSaveCompleted(bool succeeded, std::string message)
{
    m_projectSettingsSavePending = false;
    const ProjectSettingsCloseAction closeAfterSave =
        std::exchange(m_projectSettingsCloseAfterSave, ProjectSettingsCloseAction::None);

    if(!succeeded)
    {
        // The draft, the saved settings and the renderer are unchanged; a held project transition is cancelled.
        m_renderingSettingsMessage = "Project settings were not saved: " + message;
        m_renderingSettingsMessageIsError = true;

        if(closeAfterSave == ProjectSettingsCloseAction::LeaveProject && m_fileRequest)
        {
            m_fileRequest.reset();
            ReportLifecycleMessage("Project Settings could not be saved, so the project was not closed.");
        }

        return;
    }

    // The saved (validated) settings become the draft: no unsaved changes remain.
    if(m_activeProject)
    {
        m_projectSettingsDraft = m_activeProject->GetProjectSettings().settings;
    }

    m_renderingSettingsMessage = m_projectSettingsCorrections.empty() ? "Project settings saved." :
        "Project settings saved with corrections:";
    m_renderingSettingsMessageIsError = false;

    if(closeAfterSave == ProjectSettingsCloseAction::CloseWindow)
    {
        CloseProjectSettings();
    }
}

void Editor::DrawProjectSettings(const IDemoScene& demoScene, const DebugUI& debugUI)
{
    if(!m_showProjectSettings)
    {
        return;
    }

    // Categories added later (Physics, Audio, Input, ...) are one more row here and one draw function.
    struct Category
    {
        const char* name;
        void (Editor::*draw)(const DebugUI&, bool);
    };
    static constexpr std::array<Category, 6> categories{{{"Rendering", &Editor::DrawRenderingSettingsCategory},
        {"Features", &Editor::DrawFeatureSettingsCategory}, {"Matter", &Editor::DrawMatterSettingsCategory},
        {"Audio", &Editor::DrawAudioSettingsCategory}, {"Textures", &Editor::DrawTextureSettingsCategory},
        {"Meshes", &Editor::DrawMeshSettingsCategory}}};
    const std::size_t categoryIndex = (std::min)(m_projectSettingsCategory, categories.size() - 1);
    const bool audioCategory = categories[categoryIndex].draw == &Editor::DrawAudioSettingsCategory;
    // MP6 feedback 2: Matter's draft is part of the Rendering draft; its revert resets only rendering.matter.
    const bool matterCategory = categories[categoryIndex].draw == &Editor::DrawMatterSettingsCategory;
    // M-13 / mesh loading P3: Textures and Meshes have no saved settings yet, so they have nothing to revert.
    const bool cacheOnlyCategory = categories[categoryIndex].draw == &Editor::DrawTextureSettingsCategory ||
        categories[categoryIndex].draw == &Editor::DrawMeshSettingsCategory;

    ImGui::SetNextWindowSize(ImVec2(860, 660), ImGuiCond_FirstUseEver);
    bool open = true;
    const bool visible = ImGui::Begin("Project Settings", &open);
    InspectorLayout::Scope propertyRows;

    // The close button with unsaved changes asks first; without changes it closes at once.
    if(!open)
    {
        if(HasUnsavedProjectSettings())
        {
            if(m_projectSettingsCloseAction == ProjectSettingsCloseAction::None && !m_projectSettingsSavePending)
            {
                m_projectSettingsCloseAction = ProjectSettingsCloseAction::CloseWindow;
            }
        }
        else
        {
            CloseProjectSettings();
        }
    }

    if(!visible || !m_activeProject || !m_showProjectSettings)
    {
        ImGui::End();
        DrawProjectSettingsCloseConfirmation();
        return;
    }

    if(!m_projectSettingsDraft)
    {
        m_projectSettingsDraft = m_activeProject->GetProjectSettings().settings;
    }

    // Legacy section: project identity and the game startup scene, saved immediately to .engineproj. It is not
    // part of the draft below.
    if(InspectorLayout::CollapsingHeader("Project and game startup scene"))
    {
        DrawStartupSceneSection(demoScene);
    }

    const std::string blocker = ProjectSettingsSaveBlocker();
    // Play and Physics Simulation own the scene and its rendering; the settings are read-only meanwhile.
    const bool editable = !IsSceneSimulationLocked() && !m_projectSettingsSavePending;
    const float footerHeight = ImGui::GetFrameHeightWithSpacing() * 2.0f + ImGui::GetTextLineHeightWithSpacing() * 3.0f;

    ImGui::BeginChild("ProjectSettingsCategories", ImVec2(170.0f, -footerHeight), ImGuiChildFlags_Borders);

    for(std::size_t index = 0; index < categories.size(); ++index)
    {
        if(ImGui::Selectable(categories[index].name, m_projectSettingsCategory == index))
        {
            m_projectSettingsCategory = index;
        }
    }

    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("ProjectSettingsCategory", ImVec2(0.0f, -footerHeight), ImGuiChildFlags_Borders);
    const Category& category = categories[categoryIndex];
    (this->*category.draw)(debugUI, editable);
    ImGui::EndChild();

    // Footer: unsaved state and the draft transaction.
    const bool dirty = HasUnsavedProjectSettings();

    if(dirty)
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Unsaved changes");
    }
    else
    {
        InspectorLayout::TextDisabled("No unsaved changes");
    }

    ImGui::BeginDisabled(!blocker.empty());

    if(InspectorLayout::Button("Save"))
    {
        RequestProjectSettingsSave(ProjectSettingsCloseAction::None);
    }

    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(m_projectSettingsSavePending);

    if(InspectorLayout::Button("Cancel"))
    {
        CloseProjectSettings();
    }

    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!editable || cacheOnlyCategory);

    // Resets only the category on screen, so reverting Audio never touches the Rendering draft or the reverse.
    if(InspectorLayout::Button("Revert to Defaults"))
    {
        if(audioCategory)
        {
            m_projectSettingsDraft->audio = AudioSettings{};
        }
        else if(matterCategory)
        {
            m_projectSettingsDraft->rendering.matter = MatterRenderingSettings{};
        }
        else
        {
            m_projectSettingsDraft->rendering = RenderingSettings{};
        }
    }

    Tooltip(audioCategory ? "Resets the Audio draft to the Engine defaults. Nothing changes until you save." : matterCategory ?
        "Resets the Matter draft to the Engine defaults. Nothing changes until you save." :
        "Resets the Rendering draft to the Engine defaults. Nothing changes until you save.");
    ImGui::EndDisabled();

    if(!blocker.empty())
    {
        ImGui::TextWrapped("%s", blocker.c_str());
    }

    if(!m_renderingSettingsMessage.empty())
    {
        const ImVec4 errorColor(1.0f, 0.45f, 0.4f, 1.0f);
        const ImVec4 infoColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        ImGui::PushStyleColor(ImGuiCol_Text, m_renderingSettingsMessageIsError ? errorColor : infoColor);
        ImGui::TextWrapped("%s", m_renderingSettingsMessage.c_str());
        ImGui::PopStyleColor();

        for(const std::string& correction : m_projectSettingsCorrections)
        {
            ImGui::BulletText("%s", correction.c_str());
        }
    }

    ImGui::End();
    DrawProjectSettingsCloseConfirmation();
}

void Editor::DrawProjectSettingsCloseConfirmation()
{
    constexpr const char* popupName = "Unsaved Project Settings";

    if(m_projectSettingsCloseAction == ProjectSettingsCloseAction::None)
    {
        return;
    }

    if(!ImGui::IsPopupOpen(popupName))
    {
        ImGui::OpenPopup(popupName);
    }

    if(!ImGui::BeginPopupModal(popupName, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        return;
    }

    const ProjectSettingsCloseAction action = m_projectSettingsCloseAction;
    InspectorLayout::TextUnformatted("Project Settings has unsaved changes.");
    const std::string blocker = ProjectSettingsSaveBlocker();
    ImGui::BeginDisabled(!blocker.empty());

    if(InspectorLayout::Button("Save"))
    {
        m_projectSettingsCloseAction = ProjectSettingsCloseAction::None;
        RequestProjectSettingsSave(action);
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndDisabled();
    ImGui::SameLine();

    if(InspectorLayout::Button("Discard"))
    {
        // A held project transition proceeds once the draft is gone.
        CloseProjectSettings();
        ImGui::CloseCurrentPopup();
    }

    ImGui::SameLine();

    if(InspectorLayout::Button("Keep Editing"))
    {
        if(action == ProjectSettingsCloseAction::LeaveProject)
        {
            m_fileRequest.reset();
        }

        m_projectSettingsCloseAction = ProjectSettingsCloseAction::None;
        ImGui::CloseCurrentPopup();
    }

    if(!blocker.empty())
    {
        ImGui::TextWrapped("Save is unavailable: %s", blocker.c_str());
    }

    ImGui::EndPopup();
}

void Editor::DrawRenderingSettingsCategory(const DebugUI& debugUI, bool editable)
{
    RenderingSettings& draft = m_projectSettingsDraft->rendering;
    using Field = RenderingOverrideField;
    using Legacy = LegacyRenderingSettings;
    using PathTracing = PathTracingRenderingSettings;

    ImGui::PushTextWrapPos(0.0f);
    InspectorLayout::TextDisabled("Saved in ProjectSettings.json and packaged by Build Game, which renders every lighting mode.");
    ImGui::PopTextWrapPos();
    const std::size_t overrides = CountOverrides(debugUI.GetRenderingOverrides());

    if(overrides > 0)
    {
        ImGui::TextWrapped("%zu Debug panel session override%s active. Settings marked \"(session override)\" "
            "render with the Debug panel's value until it is cleared.", overrides, overrides == 1 ? " is" : "s are");
    }

    ImGui::BeginDisabled(!editable);

    ImGui::SeparatorText("General");
    const char* lightingModes[] = {"Ray Tracing", "Reference Path Tracer", "Path Tracing"};
    LightingModeChoice lightingModeChoice = GetLightingModeChoice(draft);

    if(DraftCombo("Lighting Mode", lightingModeChoice, lightingModes))
    {
        ApplyLightingModeChoice(lightingModeChoice, draft);
    }

    Tooltip("Path Tracing: ReSTIR DI direct light, ReSTIR GI and a path-traced bounce, with the SHARC radiance cache, denoised\n"
        "by DLSS Ray Reconstruction. Without Ray Reconstruction (no NVIDIA RTX GPU, its runtime missing, or it failed) Path\n"
        "Tracing is unavailable and Ray Tracing renders.");
    SessionOverrideNote(debugUI, Field::lightingMode);

    // R-45: Path Tracing needs DLSS Ray Reconstruction. Where it cannot render, say so here rather than show it as selected.
    if(lightingModeChoice == LightingModeChoice::PathTracing &&
        debugUI.GetPathTracingAvailability().availability == PathTraceRasterPrimaryAvailability::Unavailable)
    {
        ImGui::PushTextWrapPos(0.0f);
        InspectorLayout::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Path Tracing is unavailable on this PC, rendering Ray Tracing: %s",
            debugUI.GetPathTracingAvailability().reason.c_str());
        ImGui::PopTextWrapPos();
    }
    const char* toneMappers[] = {"AgX", "GT7"};
    DraftCombo("Tonemapper", draft.toneMapper, toneMappers);
    Tooltip("Final display mapping only; the lighting and accumulation are unchanged.");
    SessionOverrideNote(debugUI, Field::toneMapper);
    // Working color space (CS1-CS3): compiled into the shaders, latched at startup (Renderer/ColorSpace.h).
    const char* workingColorSpaces[] = {"Linear Rec.709 (sRGB)", "Linear Rec.2020"};
    DraftCombo("Working color space", draft.workingColorSpace, workingColorSpaces);
    Tooltip("The color space all lighting runs in. Rec.2020 has wider primaries: light bouncing between colored surfaces\n"
        "keeps its saturation, closer to real (spectral) light; white light on grey surfaces looks the same in both.\n"
        "Textures, color pickers and saved values stay sRGB (Rec.709) in both, so assets need no change. In the Editor\n"
        "it switches live once applied: shaders and pipelines are rebuilt (a few seconds the first time, faster after)\n"
        "and the lighting restarts. Built games use the saved setting.");
    SessionOverrideNote(debugUI, Field::workingColorSpace);

    if(static_cast<int>(draft.workingColorSpace) != static_cast<int>(ColorSpace::Working()))
    {
        InspectorLayout::TextDisabled("Switches when applied; this session renders in %s.", ColorSpace::DisplayName(ColorSpace::Working()));
    }
    else if(!debugUI.GetWorkingColorSpaceStatus().empty())
    {
        InspectorLayout::TextDisabled("%s", debugUI.GetWorkingColorSpaceStatus().c_str());
    }

    // F-08 HDR display output (Josh, 2026-12-15): scRGB output, GT7's HDR mode, brightness from the display or set here.
    ImGui::SeparatorText("Display");
    InspectorLayout::Checkbox("HDR output", &draft.display.hdrOutput);
    Tooltip("Shows the image in HDR on a display that has HDR on in Windows (Settings > Display > Use HDR): brighter\n"
        "highlights and GT7's wider colors. The Editor UI stays at the brightness of the Windows desktop. Elsewhere output\n"
        "is SDR, unchanged. Applies at once, in the Editor and in built games.");
    ImGui::PushTextWrapPos(0.0f);
    InspectorLayout::TextDisabled("Status: %s", debugUI.GetDisplayOutputState().c_str());

    if(draft.display.hdrOutput && draft.toneMapper == ProjectToneMapper::AgX)
    {
        InspectorLayout::TextDisabled("AgX has no HDR form: while HDR output runs the image is tone mapped with GT7 (HDR). AgX applies "
            "again in SDR.");
    }

    ImGui::PopTextWrapPos();
    ImGui::BeginDisabled(!draft.display.hdrOutput);
    const char* brightnessModes[] = {"Auto (display and Windows)", "Manual"};
    DraftCombo("HDR brightness", draft.display.brightness, brightnessModes);
    Tooltip("Auto: the display's peak brightness, and paper white (scene and UI white) at Windows' \"SDR content brightness\".\n"
        "Manual: the two values below, for displays that report wrong values.");
    ImGui::BeginDisabled(draft.display.brightness != ProjectDisplayBrightness::Manual);
    DraftSliderFloat("Paper white (nits)", draft.display.paperWhiteNits, DisplayRenderingSettings::MinimumPaperWhiteNits,
        DisplayRenderingSettings::MaximumPaperWhiteNits, "%.0f");
    Tooltip("How bright white paper (and the UI) is. 203 nits is the BT.2408 reference.");
    DraftSliderFloat("Peak brightness (nits)", draft.display.peakNits, DisplayRenderingSettings::MinimumPeakNits,
        DisplayRenderingSettings::MaximumPeakNits, "%.0f");
    Tooltip("The brightest the display can show; GT7 rolls highlights off towards it.");
    const char* displayGamuts[] = {"Auto (from the display)", "Display P3", "Rec.2020"};
    DraftCombo("Display gamut", draft.display.gamut, displayGamuts);
    Tooltip("The colors the display can show. Colors beyond it are pulled in smoothly with their hue kept, instead of the\n"
        "display clipping them. Auto reads the display's reported primaries (Display P3 when it reports none). Rec.2020 turns\n"
        "the compression off.");
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    // R1.3: the volumetric fog (environmental haze and AIR mist), in every lighting mode.
    ImGui::SeparatorText("Volumetrics");
    const char* volumetricQualities[] = {"Low (1/4 res, 32 steps)", "Medium (1/4 res, 64 steps)", "High (1/2 res, 96 steps)"};
    DraftCombo("Volumetric quality", draft.volumetrics.quality, volumetricQualities);
    Tooltip("The volumetric fog's raymarch resolution and step count, in the Editor and in built games. The Air window can\n"
        "override it for this session only.");
    SessionOverrideNote(debugUI, Field::volumetricQuality);
    const char* volumetricBases[] = {"Internal Resolution", "Output Resolution"};
    DraftCombo("Volumetric resolution basis", draft.volumetrics.resolutionBasis, volumetricBases);
    Tooltip("What the quality's resolution scales: the scene's render resolution (lower under DLSS or a render scale) or the\n"
        "output image. The fog is always composited at the output.");
    SessionOverrideNote(debugUI, Field::volumetricResolutionBasis);

    // Post processing (build/postfx): the project's base look (every effect off by default) and the quality of the expensive
    // passes. Levels may have their own look (Scene Inspector), Post Volumes blend over it, and each Camera has its lens effects.
    ImGui::SeparatorText("Post Processing");
    const char* postQualities[] = {"Medium (motion blur 16, depth of field 64 samples)", "High (24 and 96 samples, default)"};
    DraftCombo("Post quality", draft.postProcessing.quality, postQualities);
    Tooltip("Samples per pixel of motion blur and depth of field (when a Camera turns them on).");

    if(InspectorLayout::TreeNode("Project look"))
    {
        InspectorLayout::TextDisabled("Levels without their own look (Scene Inspector > Post Processing) use this one.");
        PostProcessControls::DrawLook(draft.postProcessing.look, true);
        ImGui::TreePop();
    }

    // Physical sky S4 (§4.11, §4.12.5): the sky's resources, allocated once when Engine starts.
    ImGui::SeparatorText("Sky");
    const char* environmentResolutions[] = {"512 (2 x 7 MiB)", "1024 (2 x 12 MiB, default)", "2048 (2 x 38 MiB)"};
    DraftCombo("Environment resolution", draft.sky.environmentResolution, environmentResolutions);
    Tooltip("The sky's environment (every sky type): the equirect every lighting mode lights and importance-samples from, and its\n"
        "importance tables. Two sets are kept (one shown, one rebuilt). Larger is sharper in reflections and in the 1024 HDRI\n"
        "background, and costs more memory and rebuild time.");
    const char* cubeSizes[] = {"128", "256 (default)", "512"};
    DraftCombo("Reflection cube size", draft.sky.reflectionCubeSize, cubeSizes);
    Tooltip("The GGX-prefiltered reflection cube of the sky's sets (smooth reflections of the sky in Legacy and raster lighting).");
    const char* hdriSkyQualities[] = {"1024 (the sky's sets only)", "2048 (background slot +37 MiB)",
        "4096 (background slot +149 MiB)"};
    DraftCombo("HDRI sky quality", draft.sky.hdriQuality, hdriSkyQualities);
    Tooltip("An HDRI sky's background and reflection-cube resolution: the equirect width (2048 or 4096) and a GGX cube a quarter of\n"
        "that. Lighting and importance sampling always use the sky's 1024 environment. The memory is allocated once at\n"
        "startup and never released during a session, so a change applies from the next launch, in the Editor and in built\n"
        "games.");
    InspectorLayout::TextDisabled("Applies from the next launch.");

    ImGui::SeparatorText("Levels of detail");
    DraftSliderFloat("LOD bias", draft.levelsOfDetail.bias, -LevelOfDetailRenderingSettings::MaximumBias,
        LevelOfDetailRenderingSettings::MaximumBias, "%.1f");
    Tooltip("+1 switches every mesh to coarser levels at half the distance, -1 at twice the distance. A mesh's own levels and bias\n"
        "are in its Asset Browser import settings.");
    InspectorLayout::Checkbox("RTX Mega Geometry (experimental)", &draft.levelsOfDetail.megaGeometry);
    Tooltip("Builds the geometry that rays trace from clusters of triangles, on NVIDIA GPUs that support it. It builds faster\n"
        "but traces slower. Editor only, from the next launch.");

    // Close-range displacement (materials in GeometryWithParallaxFallback).
    ImGui::SeparatorText("Displacement");
    const char* displacementQualities[] = {"Off (parallax only)", "Low (6 px triangles)", "Medium (4 px, default)",
        "High (3 px)"};
    DraftCombo("Displacement quality", draft.displacement.quality, displacementQualities);
    Tooltip("Displaced materials near the camera become real geometry, morphing smoothly into parallax mapping with\n"
        "distance. Off renders them with parallax occlusion mapping only (also in ray tracing). Smaller triangles cost more\n"
        "GPU time; a material's Geometry detail scales them.");
    DraftSliderUInt("Ray tracing budget (MB)", draft.displacement.rayTracingBudgetMegabytes,
        DisplacementRenderingSettings::MinimumRayTracingBudgetMegabytes,
        DisplacementRenderingSettings::MaximumRayTracingBudgetMegabytes);
    Tooltip("GPU memory for the displaced meshes that rays trace (shadows, reflections, path tracing). Over it, meshes\n"
        "built from then on get coarser.");

    // Foliage wind promotion.
    ImGui::SeparatorText("Foliage Wind");
    DraftSliderUInt("Promoted plants", draft.wind.promotedPlants, 0, WindRenderingSettings::MaximumPromotedPlants);
    Tooltip("The plants nearest the camera (those whose wind moves the most pixels) bend with their own wind, each in its\n"
        "own way; the others share a few poses per mesh. 0 shares poses everywhere.");
    DraftSliderUInt("Promotion triangles (thousands)", draft.wind.promotionThousands, 0,
        WindRenderingSettings::MaximumPromotionThousands);
    Tooltip("The most triangles the promoted plants' own poses may have a frame (they are bent and refit every frame).");

    // FG.3: DLSS Frame Generation (2x), in every lighting mode, Editor viewport only for now.
    ImGui::SeparatorText("DLSS Frame Generation");
    InspectorLayout::Checkbox("Frame Generation (2x)", &draft.frameGeneration.enabled);
    Tooltip("Frame Generation boosts frame rates by using AI to render additional frames: one between each pair of\n"
        "rendered frames. Needs a GeForce RTX 40 Series GPU or newer, turns NVIDIA Reflex Low Latency on, and adds some\n"
        "latency. Editor viewport only for now: built games keep the setting and ignore it.");

    if(!debugUI.IsFrameGenerationAvailable())
    {
        ImGui::PushTextWrapPos(0.0f);
        InspectorLayout::TextDisabled("Frame Generation: %s", debugUI.GetFrameGenerationState().c_str());
        ImGui::PopTextWrapPos();
    }

    // NVIDIA Reflex Low Latency, in every lighting mode, with NVIDIA's name and modes (RTX UI Developer Guidelines).
    ImGui::SeparatorText("Latency");
    DrawReflexSetting(debugUI, draft);

    if(draft.lightingMode == ProjectLightingMode::Legacy)
    {
        ImGui::SeparatorText("Ray Tracing");
        // D8: NRD is the only reflection denoiser (the setting stays readable, without a choice).
        InspectorLayout::Checkbox("NRD contribution limiter", &draft.legacy.contributionLimiter);
        SessionOverrideNote(debugUI, Field::contributionLimiter);
        InspectorLayout::Checkbox("Ray-traced sun shadows (High)", &draft.legacy.rayTracedSunShadows);
        SessionOverrideNote(debugUI, Field::rayTracedSunShadows);
        InspectorLayout::Checkbox("Enable RTGI", &draft.legacy.rtgi);
        SessionOverrideNote(debugUI, Field::rtgi);
        DraftSliderFloat("RTGI Contact AO Strength", draft.legacy.rtgiContactAOStrength, Legacy::MinimumContactAOStrength,
            Legacy::MaximumContactAOStrength, "%.2f");
        SessionOverrideNote(debugUI, Field::rtgiContactAOStrength);
        DraftSliderFloat("RTGI Contact AO Radius", draft.legacy.rtgiContactAORadius, Legacy::MinimumContactAORadius,
            Legacy::MaximumContactAORadius, "%.2f");
        SessionOverrideNote(debugUI, Field::rtgiContactAORadius);
    }
    else if(draft.lightingMode == ProjectLightingMode::ReferencePathTracer)
    {
        ImGui::Spacing();
        ImGui::TextWrapped("The Reference Path Tracer uses fixed internal quality (1 sample per frame, depth 3, roulette "
            "from depth 3, 65536 samples) and is not affected by the Path Tracing settings.");
    }
    else
    {
        PathTracingRenderingSettings& pathTracing = draft.pathTracing;

        ImGui::SeparatorText("Quality");
        DraftSliderUInt("Samples per frame", pathTracing.samplesPerFrame, 1, PathTracing::MaximumSamplesPerFrame);
        SessionOverrideNote(debugUI, Field::samplesPerFrame);
        DraftSliderUInt("Max path depth", pathTracing.maxPathDepth, 1, PathTracing::MaximumPathDepth);
        SessionOverrideNote(debugUI, Field::maxPathDepth);
        DraftSliderUInt("Roulette from depth", pathTracing.rouletteFromDepth, 1, PathTracing::MaximumRouletteDepth);
        Tooltip("First path vertex subject to Russian roulette; above the max path depth, roulette is off.");
        SessionOverrideNote(debugUI, Field::rouletteFromDepth);
        DraftSliderUInt("Sample target", pathTracing.sampleTarget, 1, PathTracing::MaximumSampleTarget,
            ImGuiSliderFlags_Logarithmic);
        Tooltip("Accumulation stops at this many samples per pixel; every change restarts accumulation.");
        SessionOverrideNote(debugUI, Field::sampleTarget);

        if(pathTracing.sampleTarget < pathTracing.samplesPerFrame)
        {
            InspectorLayout::TextDisabled("Saved as %u: the sample target is at least the samples per frame.",
                pathTracing.samplesPerFrame);
        }

        ImGui::SeparatorText("Primary Surface Replacement");
        const char* psrModes[] = {"Off", "Single-bounce", "Two-bounce"};
        DraftCombo("PSR mode", pathTracing.psrMode, psrModes);
        Tooltip("Lights surfaces seen through pure mirrors in place of the mirror (one or two mirror bounces).");
        SessionOverrideNote(debugUI, Field::psrMode);

        if(pathTracing.psrMode == ProjectPsrMode::TwoBounce && pathTracing.maxPathDepth < 3)
        {
            InspectorLayout::TextDisabled("Two-bounce needs max path depth 3 or more; single-bounce is used meanwhile.");
        }

        ImGui::SeparatorText("DLSS Super Resolution");
        InspectorLayout::Checkbox("Enable DLSS", &pathTracing.dlss);
        Tooltip("Selects DLSS Ray Reconstruction's quality: off renders DLAA (native), on the preset. Ray Tracing uses it for\n"
            "DLSS Super Resolution.");
        SessionOverrideNote(debugUI, Field::dlss);
        ImGui::BeginDisabled(!pathTracing.dlss);
        const char* dlssQualities[] = {"Quality", "Balanced", "Performance"};
        DraftCombo("DLSS quality", pathTracing.dlssQuality, dlssQualities);
        SessionOverrideNote(debugUI, Field::dlssQuality);
        ImGui::EndDisabled();

        // The estimator is chosen by the Lighting Mode entry above.
        ImGui::SeparatorText("Path tracing and denoising");
        InspectorLayout::Checkbox("PT camera jitter (experimental)", &pathTracing.cameraJitter);
        SessionOverrideNote(debugUI, Field::cameraJitter);
        InspectorLayout::Checkbox("Path-traced transparency (experimental)", &pathTracing.pathTracedTransparency);
        Tooltip("Glass materials with \"Path-traced transmission\" are traced by the path tracer (real refraction, tinted shadows)\n"
            "instead of drawn over the image by the forward layer. Other glass, and every other lighting mode, keep the forward\n"
            "layer. Off: no path-traced glass code is built or run.");
        SessionOverrideNote(debugUI, Field::pathTracedTransparency);
        InspectorLayout::TextDisabled("PT denoiser: DLSS Ray Reconstruction (the only one; its quality is the DLSS setting above).");
        const char* denoiserViews[] = {"Normal", "Temporal (demodulated)", "Spatial (demodulated)",
            "Spatial - temporal difference", "Estimated uncertainty", "History length", "Raw extraction"};
        DraftCombo("PT denoiser view", pathTracing.denoiserView, denoiserViews);
        Tooltip("Diagnostic views of the Engine denoiser's stages; Normal is the production image.");
        SessionOverrideNote(debugUI, Field::denoiserView);
        const char* signals[] = {"Diffuse lighting", "Specular"};
        DraftCombo("PT denoiser signal", pathTracing.denoiserSignal, signals);
        SessionOverrideNote(debugUI, Field::denoiserSignal);
        DraftSliderFloat("PT view exposure (stops)", pathTracing.viewExposureStops, PathTracing::MinimumViewExposureStops,
            PathTracing::MaximumViewExposureStops, "%.1f");
        SessionOverrideNote(debugUI, Field::viewExposureStops);
        DraftSliderFloat("PT difference amplification", pathTracing.differenceAmplification,
            PathTracing::MinimumDifferenceAmplification, PathTracing::MaximumDifferenceAmplification, "%.0f",
            ImGuiSliderFlags_Logarithmic);
        SessionOverrideNote(debugUI, Field::differenceAmplification);
        DraftSliderFloat("PT uncertainty floor (log10)", pathTracing.uncertaintyFloorLog10,
            PathTracing::MinimumUncertaintyFloorLog10, PathTracing::MaximumUncertaintyFloorLog10, "%.1f");
        SessionOverrideNote(debugUI, Field::uncertaintyFloorLog10);

        ImGui::SeparatorText("SHARC");
        InspectorLayout::TextDisabled("Path Tracing uses the SHARC radiance cache at the third path vertex (Debug panel, on by default).");
    }

    ImGui::EndDisabled();
    DrawRenderingRuntimeStatus(debugUI);
}

void Editor::DrawTextureSettingsCategory(const DebugUI&, bool editable)
{
    ImGui::SeparatorText("Import compression");
    ImGui::TextWrapped("PNG, JPG, TGA, BMP, PSD and GIF textures are block-compressed with the settings chosen per texture in "
        "the Inspector. The Editor encodes BC7 at Fast quality; Build Game encodes at Best quality. BC1, BC4 and BC5 "
        "use the same encoder for both.");

    ImGui::SeparatorText("Texture cache");
    const auto cache = TextureImport::CacheDirectory(m_activeProject->GetRoot());
    ImGui::TextWrapped("Compressed textures are cached in %s. The cache is disposable: anything missing is encoded "
        "again the next time it loads.", cache.string().c_str());

    ImGui::BeginDisabled(!editable);

    if(InspectorLayout::Button("Clear texture cache"))
    {
        std::error_code error;
        const auto removed = std::filesystem::remove_all(cache, error);
        m_textureCacheStatus = error ? "Could not clear everything: " + error.message() + " (files in use stay until "
            "the next clear)." : "Removed " + std::to_string(removed) + " cached files.";
    }

    ImGui::EndDisabled();

    if(!m_textureCacheStatus.empty())
    {
        ImGui::TextWrapped("%s", m_textureCacheStatus.c_str());
    }
}

// Features: engine features a project turns on or off as a whole. Saved with the rendering settings (ProjectSettings.json,
// packaged by Build Game) and applied when saved.
void Editor::DrawFeatureSettingsCategory(const DebugUI&, bool editable)
{
    RenderingSettings& draft = m_projectSettingsDraft->rendering;

    ImGui::PushTextWrapPos(0.0f);
    InspectorLayout::TextDisabled("Saved in ProjectSettings.json and packaged by Build Game.");
    ImGui::PopTextWrapPos();
    ImGui::BeginDisabled(!editable);

    ImGui::SeparatorText("Wind");
    const char* windMovements[] = {"None", "Inorganic", "Organic", "All"};
    DraftCombo("Wind movement", draft.wind.movement, windMovements);
    Tooltip("Which objects the wind moves:\n"
        "  Organic: foliage only (trees, bushes, grass, with their trunks and branches).\n"
        "  Inorganic: everything else (cloth such as awnings, hanging objects, Threads).\n"
        "  All: both.\n"
        "  None: nothing; the wind costs nothing and every mesh is drawn at rest.\n"
        "Which kind a mesh is comes from its wind profile in the Mesh Import dialog.");

    ImGui::EndDisabled();
}

// MP6 feedback 2 (Josh): the global particle pool every Matter Volume reserves its cap from, with its GPU memory.
void Editor::DrawMatterSettingsCategory(const DebugUI&, bool editable)
{
    MatterRenderingSettings& draft = m_projectSettingsDraft->rendering.matter;

    ImGui::PushTextWrapPos(0.0f);
    InspectorLayout::TextDisabled("Saved in ProjectSettings.json and packaged by Build Game.");
    ImGui::PopTextWrapPos();
    ImGui::BeginDisabled(!editable);

    ImGui::SeparatorText("Particle Pool");
    DraftSliderUInt("Global particle pool", draft.poolCapacity, MatterRenderingSettings::MinimumPoolCapacity,
        MatterRenderingSettings::MaximumPoolCapacity, ImGuiSliderFlags_Logarithmic);
    Tooltip("The most Matter particles alive at once, across every Matter Volume. Each volume reserves its cap from it; a cap\n"
        "larger than the pool holds the whole pool. Saving a new size reallocates the pool at once: the particles alive then\n"
        "are dropped and the emitters fill it again. The Matter Volume's Budgets panel shows how full it is (orange from 80%).");
    const double mebibytes = double(draft.poolCapacity) * double(MatterRenderingSettings::BytesPerParticle) / (1024.0 * 1024.0);
    InspectorLayout::TextDisabled("GPU memory: %.1f MiB (%u B a particle), plus about 4 MiB of fixed buffers.", mebibytes,
        MatterRenderingSettings::BytesPerParticle);

    ImGui::EndDisabled();
}

void Editor::DrawMeshSettingsCategory(const DebugUI&, bool editable)
{
    ImGui::SeparatorText("Mesh cache");
    const auto cache = ProjectMeshDiskCache::CacheDirectory(m_activeProject->GetRoot());
    ImGui::TextWrapped("Imported FBX meshes are cached in %s, so a scene opens without importing them again. The cache is "
        "disposable: anything missing is imported again the next time it loads.", cache.string().c_str());

    ImGui::BeginDisabled(!editable);

    if(InspectorLayout::Button("Clear mesh cache"))
    {
        std::error_code error;
        const auto removed = std::filesystem::remove_all(cache, error);
        m_meshCacheStatus = error ? "Could not clear everything: " + error.message() + " (files in use stay until "
            "the next clear)." : "Removed " + std::to_string(removed) + " cached files.";
    }

    ImGui::EndDisabled();

    if(!m_meshCacheStatus.empty())
    {
        ImGui::TextWrapped("%s", m_meshCacheStatus.c_str());
    }
}

void Editor::DrawAudioSettingsCategory(const DebugUI&, bool editable)
{
    AudioSettings& draft = m_projectSettingsDraft->audio;

    ImGui::PushTextWrapPos(0.0f);
    InspectorLayout::TextDisabled("Saved in ProjectSettings.json. Built games do not ship Steam Audio yet and run FMOD only.");
    ImGui::PopTextWrapPos();

    ImGui::SeparatorText("Steam Audio");
    ImGui::BeginDisabled(!editable);
    InspectorLayout::Checkbox("Enable Steam Audio", &draft.steamAudio);
    static constexpr const char* rayTracers[] = {"Default", "Embree"};
    DraftCombo("Ray Tracer", draft.steamAudioRayTracer, rayTracers);
    static constexpr const char* bounceChoices[] = {"8", "16", "32", "64"};
    int bounceChoice = draft.steamAudioReflectionBounces == 64 ? 3 : draft.steamAudioReflectionBounces == 32 ? 2 : draft.steamAudioReflectionBounces == 16 ? 1 : 0;

    if(InspectorLayout::Combo("Reflection Bounces", &bounceChoice, bounceChoices, IM_ARRAYSIZE(bounceChoices)))
    {
        draft.steamAudioReflectionBounces = 8u << bounceChoice;
    }

    InspectorLayout::TextDisabled("More bounces give longer tails and more reflected level, at more simulation cost. Applies from the next Play.");
    ImGui::EndDisabled();
    ImGui::PushTextWrapPos(0.0f);
    InspectorLayout::TextDisabled("Enables Steam Audio spatialization for FMOD Studio events configured with Steam Audio effects.");
    ImGui::PopTextWrapPos();

    // The runtime state comes from the audio system, never from the checkbox: Steam Audio starts (or not) once, when
    // the project opens, before its banks load, and a session never loads or unloads the plugin afterwards.
    const bool savedEnabled = m_activeProject->GetProjectSettings().settings.audio.steamAudio;
    const SteamAudioSettingsStatus status = DescribeSteamAudioSettings(savedEnabled, m_audioSystem);

    ImGui::Spacing();
    InspectorLayout::Text("Saved setting: %s", savedEnabled ? "enabled" : "disabled");
    ImGui::TextWrapped("This session: %s", status.summary.c_str());

    if(!status.detail.empty())
    {
        ImGui::PushTextWrapPos(0.0f);
        InspectorLayout::TextDisabled("%s", status.detail.c_str());
        ImGui::PopTextWrapPos();
    }

    // What runs, from the audio system: it can differ from the saved choice, which a fallback never rewrites.
    const ProjectSteamAudioRayTracer savedRayTracer = m_activeProject->GetProjectSettings().settings.audio.steamAudioRayTracer;
    bool rayTracerReloadRequired = false;

    if(m_audioSystem && status.state == SteamAudioSettingsStatus::State::Active)
    {
        const Audio::SteamAudioSimulationStats stats = m_audioSystem->GetSteamAudioSimulationStats();
        InspectorLayout::Text("Ray tracer this session: %s (requested %s)", Audio::ToString(stats.activeRayTracer), Audio::ToString(stats.requestedRayTracer));

        if(!stats.rayTracerDetail.empty())
        {
            ImGui::PushTextWrapPos(0.0f);
            InspectorLayout::TextDisabled("%s", stats.rayTracerDetail.c_str());
            ImGui::PopTextWrapPos();
        }

        rayTracerReloadRequired = (savedRayTracer == ProjectSteamAudioRayTracer::Embree) !=
            (stats.requestedRayTracer == Audio::SteamAudioRayTracer::Embree);
    }

    if(draft.steamAudio != savedEnabled || draft.steamAudioRayTracer != savedRayTracer)
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Save, then reload the project to apply the Steam Audio setting.");
    }
    else if(rayTracerReloadRequired)
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Reload the project to apply the Ray Tracer setting.");
    }
    else if(status.reloadRequired)
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Reload the project to apply the Steam Audio setting.");
    }
}

void Editor::DrawRenderingRuntimeStatus(const DebugUI& debugUI)
{
    ImGui::Spacing();

    if(!InspectorLayout::CollapsingHeader("Runtime status (not saved)"))
    {
        return;
    }

    // The renderer's publications of the last frame, as the Debug panel shows them.
    const DebugUI::RenderingStatus status = debugUI.GetRenderingStatus();
    InspectorLayout::Text("Lighting mode: requested %s, rendering %s (%s)", GetLightingModeDisplayName(status.transition.requested),
        GetLightingModeDisplayName(status.transition.active), GetLightingModeStageLabel(status.transition.stage));

    if(status.transition.requested == RendererLightingMode::PathTracedRasterPrimaryReSTIRPT)
    {
        InspectorLayout::Text("PSR: %s active", PsrChainName(status.psrActiveChain));

        if(status.psrRequested && !status.psrUnavailable.empty())
        {
            ImGui::TextWrapped("PSR status: %s", status.psrUnavailable.c_str());
        }

        if(!status.denoiserPreparation.empty())
        {
            ImGui::TextWrapped("Denoiser: %s", status.denoiserPreparation.c_str());
        }
    }

    ImGui::TextWrapped("DLSS: %s", status.dlssState.c_str());

    if(!status.dlssDetail.empty())
    {
        ImGui::TextWrapped("%s", status.dlssDetail.c_str());
    }

    ImGui::TextWrapped("DLSS Frame Generation: %s", debugUI.GetFrameGenerationState().c_str());
    const ReflexStatus& reflex = debugUI.GetReflexStatus();
    ImGui::TextWrapped("NVIDIA Reflex: %s", DescribeReflexStatus(reflex).c_str());

    if(reflex.latencyValid)
    {
        InspectorLayout::Text("Render latency %.1f ms (simulation start to GPU end, %u frames); GPU frame %.1f ms; last sleep %.2f ms",
            reflex.averageRenderLatencyMilliseconds, reflex.latencyFrames, reflex.averageGpuFrameMilliseconds,
            reflex.lastSleepMilliseconds);
    }

    if(status.pathTraceActiveLastFrame)
    {
        InspectorLayout::Text("Accumulated %u samples per pixel (%.2f MiB)", status.accumulatedSamples,
            static_cast<double>(status.accumulationBytes) / (1024.0 * 1024.0));
    }

    InspectorLayout::Text("SHARC: %s (%.1f MiB)", status.sharc.active ? "active" : "inactive",
        static_cast<double>(status.sharc.cacheBytes) / (1024.0 * 1024.0));

    if(!status.sharc.preparation.empty())
    {
        ImGui::TextWrapped("SHARC: %s", status.sharc.preparation.c_str());
    }
}

void Editor::DrawStartupSceneSection(const IDemoScene& demoScene)
{
    const auto* manifest = m_activeProject->GetManifest();
    const auto& root = m_activeProject->GetRoot();

    InspectorLayout::TextDisabled("Shared project settings, stored in the project's .engineproj file");
    ImGui::TextWrapped("Name: %s", manifest ? manifest->GetDisplayName().c_str() : "Legacy project");
    ImGui::TextWrapped("Location: %s", PathText(root).c_str());
    ImGui::TextWrapped("Project ID: %s", manifest ? manifest->GetProjectID().ToString().c_str() : "manifestless");

    ImGui::Separator();
    InspectorLayout::TextUnformatted("Game Startup Scene");

    const auto configured = manifest ? manifest->GetStartupScene() : std::filesystem::path{};

    if(configured.empty())
    {
        ImGui::TextWrapped("Not set: Build Game uses the active saved scene.");
    }
    else
    {
        ImGui::TextWrapped("%s (explicit)", PathText(configured).c_str());
    }

    if(!m_startupSceneCandidatesListed)
    {
        ListStartupSceneCandidates();
    }

    const auto* activeScene = SavedActiveScene(demoScene);
    const bool editable = manifest && !m_startupSceneRequest.has_value();
    ImGui::BeginDisabled(!editable);

    const std::string preview = configured.empty() ? "Use active saved scene" : PathText(configured);

    if(InspectorLayout::BeginCombo("Startup scene", preview.c_str()))
    {
        if(ImGui::Selectable("Use active saved scene", configured.empty()) && !configured.empty())
        {
            m_startupSceneRequest = std::filesystem::path{};
        }

        for(const auto& candidate : m_startupSceneCandidates)
        {
            const auto relative = candidate.lexically_relative(root);
            const bool selected = !configured.empty() && ProjectAssetRegistry::PathsEqual(relative, configured);

            if(ImGui::Selectable(PathText(relative).c_str(), selected) && !selected)
            {
                m_startupSceneRequest = candidate;
            }
        }

        ImGui::EndCombo();
    }

    ImGui::BeginDisabled(!activeScene);

    if(InspectorLayout::Button("Use Active Scene"))
    {
        m_startupSceneRequest = activeScene->GetScenePath();
    }

    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(configured.empty());

    if(InspectorLayout::Button("Clear"))
    {
        m_startupSceneRequest = std::filesystem::path{};
    }

    ImGui::EndDisabled();
    ImGui::SameLine();

    if(InspectorLayout::Button("Refresh List"))
    {
        ListStartupSceneCandidates();
    }

    ImGui::EndDisabled();

    if(!manifest)
    {
        ImGui::TextWrapped("This project has no manifest, so shared settings cannot be changed.");
    }

    if(!m_projectSettingsMessage.empty())
    {
        const ImVec4 errorColor(1.0f, 0.45f, 0.4f, 1.0f);
        const ImVec4 infoColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        ImGui::PushStyleColor(ImGuiCol_Text, m_projectSettingsMessageIsError ? errorColor : infoColor);
        ImGui::TextWrapped("%s", m_projectSettingsMessage.c_str());
        ImGui::PopStyleColor();
    }

}

ProjectFileAssociation::RegistryLocation Editor::FileAssociationLocation() const
{
#if defined(ENGINE_HAS_VERIFICATION)
    if(m_fileAssociationLocationForVerification)
    {
        return *m_fileAssociationLocationForVerification;
    }
#endif

    return ProjectFileAssociation::CurrentUser();
}

void Editor::RefreshFileAssociationStatus()
{
    const auto executable = ProjectFileAssociation::CurrentExecutable();
    m_fileAssociationStatus = ProjectFileAssociation::ReadStatus(FileAssociationLocation(), executable);
    m_fileAssociationEffectiveExecutable = ProjectFileAssociation::QueryEffectiveExecutable();
    m_fileAssociationStatusRead = true;
}

void Editor::DrawFileAssociation()
{
    if(!m_showFileAssociation)
    {
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(620, 330), ImGuiCond_FirstUseEver);

    if(!ImGui::Begin("Windows File Association", &m_showFileAssociation))
    {
        ImGui::End();
        return;
    }

    InspectorLayout::Scope propertyRows;

    if(!m_fileAssociationStatusRead)
    {
        RefreshFileAssociationStatus();
    }

    const auto executable = ProjectFileAssociation::CurrentExecutable();

    InspectorLayout::TextDisabled("Personal Windows preference for this user; not stored in any project");
    ImGui::TextWrapped("Status: %s", ProjectFileAssociation::Describe(m_fileAssociationStatus).c_str());

    const auto effective = m_fileAssociationEffectiveExecutable.empty() ?
        std::string("none") :
        PathText(m_fileAssociationEffectiveExecutable);
    ImGui::TextWrapped("Windows currently opens .engineproj files with: %s", effective.c_str());
    ImGui::TextWrapped("This Editor: %s", PathText(executable).c_str());

    ImGui::Separator();
    ImGui::BeginDisabled(m_fileAssociationConfirmReplace);

    if(InspectorLayout::Button("Register .engineproj with this Editor"))
    {
        const auto result = ProjectFileAssociation::Register(FileAssociationLocation(), executable, false,
            m_fileAssociationMessage);
        m_fileAssociationConfirmReplace = result == ProjectFileAssociation::ChangeResult::NeedsConfirmation;
        RefreshFileAssociationStatus();
    }

    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(m_fileAssociationStatus.registeredExecutable.empty() || m_fileAssociationConfirmReplace);

    const bool stale = m_fileAssociationStatus.state == ProjectFileAssociation::State::StaleRegistration;

    if(InspectorLayout::Button(stale ? "Remove Stale Registration" : "Unregister"))
    {
        ProjectFileAssociation::Unregister(FileAssociationLocation(), executable, m_fileAssociationMessage);
        RefreshFileAssociationStatus();
    }

    ImGui::EndDisabled();
    ImGui::SameLine();

    if(InspectorLayout::Button("Refresh"))
    {
        RefreshFileAssociationStatus();
    }

    if(m_fileAssociationConfirmReplace)
    {
        ImGui::Separator();
        ImGui::TextWrapped("%s", m_fileAssociationMessage.c_str());

        if(InspectorLayout::Button("Replace for This User"))
        {
            ProjectFileAssociation::Register(FileAssociationLocation(), executable, true,
                m_fileAssociationMessage);
            m_fileAssociationConfirmReplace = false;
            RefreshFileAssociationStatus();
        }

        ImGui::SameLine();

        if(InspectorLayout::Button("Keep Existing"))
        {
            m_fileAssociationConfirmReplace = false;
            m_fileAssociationMessage = "The existing association was kept.";
        }
    }
    else if(!m_fileAssociationMessage.empty())
    {
        ImGui::Separator();
        ImGui::TextWrapped("%s", m_fileAssociationMessage.c_str());
    }

    ImGui::Separator();
    ImGui::TextWrapped("Windows may keep using a program chosen in Settings > Apps > Default apps or with "
        "\"Open with > Always\". Engine never changes that protected choice; select Engine Project there if needed.");

    ImGui::End();
}

void Editor::DrawProjectOwnershipLost()
{
    constexpr const char* popupName = "Project ownership lost";

    if(m_projectOwnershipMessage.empty())
    {
        return;
    }

    if(!ImGui::IsPopupOpen(popupName))
    {
        ImGui::OpenPopup(popupName);
    }

    ImGui::SetNextWindowSize(ImVec2(560, 0), ImGuiCond_Appearing);

    if(ImGui::BeginPopupModal(popupName, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::PushTextWrapPos(530);
        InspectorLayout::TextUnformatted("The Editor can no longer verify that it exclusively owns this project's manifest. "
            "Saving, building and other project changes are disabled. Other Editors are still kept out.");
        ImGui::Separator();
        InspectorLayout::TextUnformatted(m_projectOwnershipMessage.c_str());
        ImGui::Separator();
        InspectorLayout::TextUnformatted("Retry checks ownership again. Close Editor shuts down without writing to the "
            "project; unsaved scene changes cannot be saved in this state.");
        ImGui::PopTextWrapPos();

        if(InspectorLayout::Button("Retry"))
        {
            m_ownershipAction = OwnershipAction::Retry;
        }

        ImGui::SameLine();

        if(InspectorLayout::Button("Close Editor"))
        {
            m_ownershipAction = OwnershipAction::Close;
        }

        ImGui::EndPopup();
    }
}
