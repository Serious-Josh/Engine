// Asset editor tabs AE3/AE4: the material Details panel and its editing session (MaterialDetailsPanel.h). The persistence
// rules (autosave, external-change conflict, leave confirmation, working and saved revisions) moved here unchanged from
// InspectorPanel; the property layout is the AE3 category layout.
#include "MaterialDetailsPanel.h"

#include "Editor/SliderInput.h"
#include "ColorInputControls.h"
#include "EditorFilesystemCache.h"
#include "EditorIcons.h"
#include "InspectorNumericDrag.h"
#include "Project/ProjectManifest.h"
#include "Project/ProjectPaths.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/TextureImportSettings.h"
#include "Renderer/Material.h"
#include "Renderer/OpenPBRMaterialParameters.h"
#include "Renderer/Renderer.h"
#include "Scene/MaterialParameterPropagation.h"
#include "imgui_internal.h"
#include "Renderer/ImageLoader.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <exception>
#include <fstream>
#include <iterator>
#include <limits>
#include <utility>

namespace
{
    constexpr double AutosaveIdleSeconds = 0.4;

    const char* TextureAvailabilityReason(const AssetRecord& record, AssetAvailability availability)
    {
        if(record.type != AssetType::Texture)
        {
            return "Registry type mismatch: expected Texture.";
        }

        if(!ValidateAssetRecord(record))
        {
            return "Invalid registry record or project-relative path.";
        }

        switch(availability)
        {
        case AssetAvailability::Available: return "Available";
        case AssetAvailability::Missing: return "Missing file at the registered path.";
        case AssetAvailability::InvalidPath: return "Unsafe path, project escape, or non-file destination.";
        case AssetAvailability::Unreadable: return "File or project path is inaccessible.";
        case AssetAvailability::NotRegistered: return "Asset is no longer registered.";
        default: return "Unknown availability.";
        }
    }

    bool ReadMaterialBytes(const std::filesystem::path& path, std::string& bytes)
    {
        std::ifstream file(path, std::ios::binary);

        if(!file)
        {
            return false;
        }

        bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        return !file.bad();
    }

    bool EqualMaterials(const MaterialAssetData& a, const MaterialAssetData& b)
    {
        const auto sameFloat = [](float left, float right)
        {
            // A stable invalid draft must not be mistaken for a new edit every frame.
            return left == right || (std::isnan(left) && std::isnan(right));
        };
        const auto sameVector = [&sameFloat](const auto& left, const auto& right)
        {
            return std::equal(left.begin(), left.end(), right.begin(), sameFloat);
        };

        const bool base = sameVector(a.baseColor, b.baseColor) && sameFloat(a.baseWeight, b.baseWeight) &&
            sameFloat(a.metallic, b.metallic) && sameFloat(a.diffuseRoughness, b.diffuseRoughness);
        const bool specular = sameFloat(a.roughness, b.roughness) && sameFloat(a.ior, b.ior) &&
            sameFloat(a.specularWeight, b.specularWeight) && sameVector(a.specularColor, b.specularColor) &&
            sameFloat(a.anisotropy, b.anisotropy) && sameFloat(a.anisotropyRotationDegrees, b.anisotropyRotationDegrees);
        const bool coat = sameFloat(a.coatWeight, b.coatWeight) && sameVector(a.coatColor, b.coatColor) &&
            sameFloat(a.coatRoughness, b.coatRoughness) && sameFloat(a.coatIor, b.coatIor) &&
            sameFloat(a.coatDarkening, b.coatDarkening) && a.coatFollowsBaseNormal == b.coatFollowsBaseNormal;
        const bool fuzzAndFilm = sameFloat(a.fuzzWeight, b.fuzzWeight) && sameVector(a.fuzzColor, b.fuzzColor) &&
            sameFloat(a.fuzzRoughness, b.fuzzRoughness) && sameFloat(a.thinFilmWeight, b.thinFilmWeight) &&
            sameFloat(a.thinFilmThickness, b.thinFilmThickness) && sameFloat(a.thinFilmIor, b.thinFilmIor);
        const bool occlusion = sameFloat(a.aoDiffuse, b.aoDiffuse) && sameFloat(a.aoSpecularWeight, b.aoSpecularWeight);
        const bool detail = a.surfaceDetailMode == b.surfaceDetailMode && sameFloat(a.heightScale, b.heightScale) &&
            sameFloat(a.heightBias, b.heightBias) && a.parallaxSilhouette == b.parallaxSilhouette &&
            a.wallTexture == b.wallTexture && a.displacementGeometry == b.displacementGeometry &&
            a.preferARM == b.preferARM && sameVector(a.uvTiling, b.uvTiling) && sameVector(a.uvOffset, b.uvOffset);

        const bool textures = a.baseColorTexture == b.baseColorTexture && a.normalTexture == b.normalTexture &&
            a.roughnessTexture == b.roughnessTexture && a.metallicTexture == b.metallicTexture;
        const bool packedTextures = a.armTexture == b.armTexture && a.aoTexture == b.aoTexture &&
            a.heightTexture == b.heightTexture;
        const bool opacity = a.opacityMode == b.opacityMode && sameFloat(a.geometryOpacity, b.geometryOpacity) &&
            sameFloat(a.opacityCutoff, b.opacityCutoff) && a.twoSided == b.twoSided && a.airSolid == b.airSolid &&
            a.distantCutout == b.distantCutout && a.opacityTexture == b.opacityTexture;
        const bool transmission = sameFloat(a.transmissionWeight, b.transmissionWeight) &&
            sameVector(a.transmissionColor, b.transmissionColor) && sameFloat(a.transmissionDepth, b.transmissionDepth) &&
            a.thinWalled == b.thinWalled && a.refractionModel == b.refractionModel && a.screenRefraction == b.screenRefraction &&
            a.pathTracedTransmission == b.pathTracedTransmission;
        const bool emission = sameFloat(a.emissionLuminance, b.emissionLuminance) &&
            sameVector(a.emissionColor, b.emissionColor) && a.emissionInput == b.emissionInput && a.emissionTexture == b.emissionTexture;
        const bool forward = a.shadowMode == b.shadowMode && a.renderOrder == b.renderOrder && a.passOrder == b.passOrder;
        const bool subsurface = sameFloat(a.subsurfaceWeight, b.subsurfaceWeight) &&
            sameVector(a.subsurfaceColor, b.subsurfaceColor) && sameFloat(a.subsurfaceAnisotropy, b.subsurfaceAnisotropy) &&
            sameFloat(a.subsurfaceRadius, b.subsurfaceRadius) && sameVector(a.subsurfaceRadiusScale, b.subsurfaceRadiusScale) &&
            a.subsurfaceTintByBaseTexture == b.subsurfaceTintByBaseTexture && a.subsurfaceTexture == b.subsurfaceTexture;
        const bool layerMaps = a.coatTintByBaseTexture == b.coatTintByBaseTexture &&
            a.fuzzTintByBaseTexture == b.fuzzTintByBaseTexture && a.layersTexture == b.layersTexture &&
            a.specularTexture == b.specularTexture && a.anisotropyTexture == b.anisotropyTexture;
        const bool vertexColor = a.vertexColorTint == b.vertexColorTint && a.vertexColorRoutes == b.vertexColorRoutes &&
            a.vertexColorInverts == b.vertexColorInverts;

        return base && specular && coat && fuzzAndFilm && occlusion && detail && textures && packedTextures && opacity &&
            transmission && emission && forward && subsurface && layerMaps && vertexColor &&
            a.decalGroups == b.decalGroups && a.acceptsAccumulation == b.acceptsAccumulation &&
            a.porosity.has_value() == b.porosity.has_value() && (!a.porosity || sameFloat(*a.porosity, *b.porosity));
    }

    // Starting values for thin-walled translucency (design §2.1). They are by eye, not measured materials. Presets that
    // need the base color texture leave base_color alone; all of them tint the transmitted light by that texture.
    struct SubsurfacePreset
    {
        const char* name;
        bool setsBaseColor;
        std::array<float, 3> baseColor;
        float weight;
        std::array<float, 3> color;
        float anisotropy;
    };

    constexpr SubsurfacePreset SubsurfacePresets[] = {
        {"Leaf", false, {}, 0.5f, {0.55f, 0.75f, 0.2f}, 0.3f},
        {"Paper", true, {0.85f, 0.85f, 0.85f}, 0.6f, {0.9f, 0.9f, 0.9f}, 0.0f},
        {"Canvas awning", false, {}, 0.3f, {1.0f, 1.0f, 1.0f}, 0.0f},
        {"Fabric lampshade", true, {0.9f, 0.85f, 0.7f}, 0.7f, {0.9f, 0.8f, 0.65f}, 0.2f},
        {"Curtain / blind", false, {}, 0.4f, {0.9f, 0.9f, 0.9f}, 0.0f},
        {"Poster on a lightbox", false, {}, 0.8f, {1.0f, 1.0f, 1.0f}, 0.4f},
    };

    // Mirrors Material::IsThinTranslucent for the asset being edited.
    bool IsThinTranslucent(const MaterialAssetData& material)
    {
        const float brightest = (std::max)({material.subsurfaceColor[0], material.subsurfaceColor[1],
            material.subsurfaceColor[2]});

        return material.thinWalled && material.subsurfaceWeight > 0.0f && material.transmissionWeight <= 0.0f &&
            !MaterialRendersForward(material.opacityMode, material.transmissionWeight) && brightest > 0.0f;
    }

    std::string Lowercase(std::string_view text)
    {
        std::string lower(text);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char character)
        {
            return static_cast<char>(std::tolower(character));
        });
        return lower;
    }

    std::string FilenameLabel(const std::string& filename, float width)
    {
        if(width <= 0.0f)
        {
            return {};
        }

        if(ImGui::CalcTextSize(filename.c_str()).x <= width)
        {
            return filename;
        }

        std::string label = filename;

        while(!label.empty() && ImGui::CalcTextSize((label + "...").c_str()).x > width)
        {
            // Remove a complete UTF-8 code point before adding the ellipsis.
            size_t last = label.size() - 1;

            while(last > 0 && (static_cast<unsigned char>(label[last]) & 0xc0) == 0x80)
            {
                --last;
            }

            label.resize(last);
        }

        return label.empty() ? std::string() : label + "...";
    }

    // A dashed square: an empty texture slot.
    void DrawDashedRectangle(ImDrawList& draw, ImVec2 minimum, ImVec2 maximum, ImU32 color)
    {
        constexpr float dash = 3.0f;
        const auto dashedLine = [&](ImVec2 from, ImVec2 to)
        {
            const float length = std::hypot(to.x - from.x, to.y - from.y);
            const ImVec2 step((to.x - from.x) / length, (to.y - from.y) / length);

            for(float offset = 0.0f; offset < length; offset += dash * 2.0f)
            {
                const float end = (std::min)(offset + dash, length);
                draw.AddLine(ImVec2(from.x + step.x * offset, from.y + step.y * offset),
                    ImVec2(from.x + step.x * end, from.y + step.y * end), color);
            }
        };

        dashedLine(minimum, ImVec2(maximum.x, minimum.y));
        dashedLine(ImVec2(maximum.x, minimum.y), maximum);
        dashedLine(maximum, ImVec2(minimum.x, maximum.y));
        dashedLine(ImVec2(minimum.x, maximum.y), minimum);
    }

    // A circular "reset" arrow (the mockup's reset-to-default mark), drawn into a square.
    void DrawResetArrow(ImDrawList& draw, ImVec2 minimum, float size, ImU32 color)
    {
        const ImVec2 center(minimum.x + size * 0.5f, minimum.y + size * 0.5f);
        const float radius = size * 0.28f;
        constexpr float start = 3.14159265f * -0.15f;
        constexpr float end = 3.14159265f * 1.45f;
        draw.PathArcTo(center, radius, start, end, 12);
        draw.PathStroke(color, 0, 1.5f);

        // The arrowhead at the arc's start, pointing along it (counter-clockwise).
        const ImVec2 tip(center.x + std::cos(start) * radius, center.y + std::sin(start) * radius);
        const float head = size * 0.18f;
        draw.AddTriangleFilled(ImVec2(tip.x - head, tip.y - head * 0.2f), ImVec2(tip.x + head, tip.y - head * 0.2f),
            ImVec2(tip.x, tip.y + head * 1.1f), color);
    }

    constexpr InspectorDragSpec UnitIntervalDrag{0.005f, 0.0f, 1.0f, true, "%.4f"};
    constexpr InspectorDragSpec IorDrag{0.005f, 1.0f, 3.0f, false, "%.4f"};
    const MaterialAssetData Defaults{};

    template<typename Value>
    bool Differs(const Value& value, const Value& defaultValue)
    {
        return !(value == defaultValue);
    }

    // Category names; also the keys of their remembered open state.
    constexpr const char* BaseCategory = "Base";
    constexpr const char* SpecularCategory = "Specular";
    constexpr const char* NormalReliefCategory = "Normal & relief";
    constexpr const char* PackingCategory = "Packing & mapping";
    constexpr const char* LayersCategory = "Layers";
    constexpr const char* SubsurfaceCategory = "Subsurface & thin-walled";
    constexpr const char* OpacityCategory = "Opacity & sides";
    constexpr const char* TransmissionCategory = "Transmission";
    constexpr const char* EmissionCategory = "Emission";
    constexpr const char* EngineCategory = "Engine";
}

// One category's rows. The label sits in a left column; the value widget, an inline texture tile and the reset arrow
// follow on the same line. While the search box holds text, only rows whose label (or whose category or section name)
// contains it are drawn. A measuring pass draws nothing: it only records whether any row matched, so the panel can skip
// a category before drawing its header.
class MaterialDetailsPanel::PropertyRows
{
public:
    PropertyRows(std::string_view search, bool measuring, std::string_view category) :
        m_search(Lowercase(search)), m_measuring(measuring)
    {
        m_sections.push_back(Lowercase(category));
        const float width = ImGui::GetContentRegionAvail().x;
        m_labelWidth = std::clamp(width * 0.36f, 70.0f, 170.0f);
    }

    bool Measuring() const noexcept
    {
        return m_measuring;
    }

    bool Searching() const noexcept
    {
        return !m_search.empty();
    }

    bool Matched() const noexcept
    {
        return m_matched;
    }

    // A sub-section (Coat, Fuzz, Thin film). Searching or measuring: no header, the rows are tested directly. The section
    // name takes part in the search, so "coat" finds every Coat row. Call EndSection after a true return.
    bool BeginSection(const char* name, bool& open)
    {
        m_sections.push_back(Lowercase(name));

        if(m_measuring || Searching())
        {
            ImGui::PushID(name);
            return true;
        }

        ImGui::SetNextItemOpen(open, ImGuiCond_Always);
        open = ImGui::TreeNodeEx(name, ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_NoTreePushOnOpen |
            ImGuiTreeNodeFlags_Framed);

        if(!open)
        {
            m_sections.pop_back();
            return false;
        }

        ImGui::PushID(name);
        return true;
    }

    void EndSection()
    {
        ImGui::PopID();
        m_sections.pop_back();
    }

    // False: the row is filtered out (or this is the measuring pass) and must not be drawn.
    bool Begin(const char* label)
    {
        if(!Accepts(label))
        {
            return false;
        }

        m_matched = true;

        if(m_measuring)
        {
            return false;
        }

        ImGui::AlignTextToFramePadding();
        const ImVec2 position = ImGui::GetCursorScreenPos();
        const float clipRight = position.x + m_labelWidth - ImGui::GetStyle().ItemSpacing.x;
        ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), ImVec2(position.x, position.y + ImGui::GetStyle().FramePadding.y),
            ImVec2(clipRight, position.y + ImGui::GetFrameHeight()), clipRight, label, nullptr, nullptr);
        ImGui::Dummy(ImVec2(m_labelWidth, ImGui::GetFrameHeight()));

        if(ImGui::IsItemHovered() && ImGui::CalcTextSize(label).x > m_labelWidth - ImGui::GetStyle().ItemSpacing.x)
        {
            ImGui::SetTooltip("%s", label);
        }

        ImGui::SameLine(0.0f, 0.0f);
        m_rowLabel = label;
        return true;
    }

    // The value widget's width, leaving room for `trailing` pixels (an inline texture slot) and the reset arrow.
    float ValueWidth(float trailing = 0.0f) const
    {
        const float available = ImGui::GetContentRegionAvail().x - trailing - ResetReserve();
        return (std::max)(40.0f, available);
    }

    static float ResetReserve()
    {
        return ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x;
    }

    // The reset-to-default arrow at the row's right edge, shown only for a changed property. True when clicked.
    bool Reset(bool changed)
    {
        if(!changed || m_rowLabel.empty())
        {
            return false;
        }

        const float size = ImGui::GetFrameHeight();
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - size);
        ImGui::PushID(m_rowLabel.c_str());
        const bool clicked = ImGui::InvisibleButton("##ResetToDefault", ImVec2(size, size));
        const bool hovered = ImGui::IsItemHovered();
        const ImU32 color = hovered ? IM_COL32(169, 205, 245, 255) : IM_COL32(127, 182, 240, 255);
        DrawResetArrow(*ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), size, color);
        ImGui::SetItemTooltip("Reset to default");
        ImGui::PopID();
        return clicked;
    }

    // A full-width note under the current row (hints, warnings).
    static void Note(const char* text)
    {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", text);
        ImGui::PopTextWrapPos();
    }

private:
    bool Accepts(const char* label) const
    {
        if(m_search.empty())
        {
            return true;
        }

        if(Lowercase(label).find(m_search) != std::string::npos)
        {
            return true;
        }

        return std::any_of(m_sections.begin(), m_sections.end(), [this](const std::string& section)
        {
            return section.find(m_search) != std::string::npos;
        });
    }

    std::string m_search;
    std::vector<std::string> m_sections;
    std::string m_rowLabel;
    float m_labelWidth = 120.0f;
    bool m_measuring = false;
    bool m_matched = false;
};

MaterialDetailsPanel::~MaterialDetailsPanel()
{
    DismissTexturePicker();
    PruneTextureThumbnailRequests(m_inlineTileRequests, true);
}

void MaterialDetailsPanel::SetServices(const Services& services)
{
    m_services = services;
}

bool& MaterialDetailsPanel::CategoryOpen(std::string_view category, bool defaultOpen)
{
    auto& state = m_services.categories ? m_services.categories->open : m_ownCategories.open;
    const auto [entry, inserted] = state.try_emplace(std::string(category), defaultOpen);
    return entry->second;
}

bool MaterialDetailsPanel::Load(const AssetRecord& record, const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    DismissTexturePicker();
    EndWorkingMaterial();
    m_lastWorkingDraft.reset();
    m_lastWorkingBaseline.reset();
    ++m_texturePickerGeneration;
    ++m_previewTextureRefresh;
    m_textureSearch.fill(0);
    m_texturePickerRegistry.clear();
    m_textureChoices.clear();
    ++m_textureChoicesGeneration;
    m_refreshTextureChoices = true;
    m_projectRoot = paths.GetRoot();
    m_savedMaterial.reset();
    m_savedBytes.clear();
    m_externalConflict = false;
    m_showConflictConfirmation = false;
    m_saveScheduled = false;
    m_leaveFlushAttempted = false;
    m_persistenceState = PersistenceState::Saved;
    m_record.reset();
    m_material.reset();
    m_status.clear();
    m_featuresInUse.clear();

    const AssetRecord* current = registry.Find(record.id);

    if(!current || current->type != AssetType::Material)
    {
        m_status = "This .material file is not registered in the live project asset registry.";
        return false;
    }

    m_record = *current;
    const auto resolution = ProjectAssetResolver::Resolve(paths, registry, m_record->id);

    if(resolution.status != AssetAvailability::Available)
    {
        switch(resolution.status)
        {
        case AssetAvailability::Missing: m_status = "The registered material file is missing."; break;
        case AssetAvailability::InvalidPath: m_status = "The registered material path is invalid or outside its project category."; break;
        case AssetAvailability::Unreadable: m_status = "The registered material path is inaccessible."; break;
        default: m_status = "The material is no longer registered."; break;
        }

        return false;
    }

    std::string before;

    if(!ReadMaterialBytes(resolution.resolvedPath, before))
    {
        m_status = "Cannot read the material file.";
        return false;
    }

    MaterialAssetData material;

    if(!MaterialAssetSerializer::LoadFromFile(resolution.resolvedPath, material, &m_status))
    {
        return false;
    }

    std::string after;

    if(!ReadMaterialBytes(resolution.resolvedPath, after) || before != after)
    {
        m_status = "Material changed during loading. Refresh to retry.";
        return false;
    }

    m_savedBytes = std::move(after);
    m_savedMaterial = material;
    m_featureBaseline = material;
    m_material = std::move(material);
    m_status.clear();
    return true;
}

void MaterialDetailsPanel::UpdateRecordPath(const std::filesystem::path& relativePath)
{
    if(m_record)
    {
        m_record->relativePath = relativePath;
    }
}

bool MaterialDetailsPanel::TextureSelectionValid() const
{
    if(!m_drawRegistry || !m_drawPaths || !m_record)
    {
        return false;
    }

    const AssetRecord* current = m_drawRegistry->Find(m_record->id);
    return current && current->type == AssetType::Material && current->relativePath == m_record->relativePath &&
        m_drawPaths->GetRoot() == m_projectRoot;
}

void MaterialDetailsPanel::Draw(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool protectedAction)
{
    m_texturePickerDrawn = false;
    m_drawPaths = &paths;
    m_drawRegistry = &registry;

    if(protectedAction)
    {
        DismissTexturePicker();
    }

    for(auto& [identity, request] : m_inlineTileRequests)
    {
        request.visible = false;
    }

    DrawHeader(paths, registry);

    if(m_material)
    {
        const MaterialAssetData before = *m_material;
        DrawCategories(paths, registry);
        DetectChanges(before);
    }

    if(!m_texturePickerDrawn)
    {
        DismissTexturePicker();
    }

    PruneTextureThumbnailRequests(m_inlineTileRequests, false);
    m_drawPaths = nullptr;
    m_drawRegistry = nullptr;
}

void MaterialDetailsPanel::DetectChanges(const MaterialAssetData& before)
{
    if(EqualMaterials(before, *m_material))
    {
        return;
    }

    m_lastPropertyChangeTime = ImGui::GetTime();
    m_saveScheduled = HasUnsavedChanges() && !m_externalConflict;
    m_persistenceState = m_externalConflict ? PersistenceState::Failed : PersistenceState::Waiting;

    if(!m_externalConflict)
    {
        m_status.clear();
    }
}

void MaterialDetailsPanel::Update(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool protectedAction)
{
    if(!m_material)
    {
        return;
    }

    if(!HasUnsavedChanges())
    {
        m_saveScheduled = false;
        m_persistenceState = m_externalConflict ? PersistenceState::Failed : PersistenceState::Saved;
        return;
    }

    // Do not write during mouse dragging. Text focus alone must not prevent an idle save.
    const bool settled = ImGui::GetTime() - m_lastPropertyChangeTime >= AutosaveIdleSeconds;

    if(m_saveScheduled && settled && !protectedAction && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        Save(paths, registry);
    }
}

void MaterialDetailsPanel::DrawHeader(const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    const ImGuiStyle& style = ImGui::GetStyle();

    if(m_record)
    {
        const auto name = m_record->relativePath.stem().string();
        const auto path = m_record->relativePath.generic_string();
        const float buttonsWidth = ImGui::CalcTextSize("Revert").x + ImGui::CalcTextSize("Locate").x +
            ImGui::CalcTextSize("...").x + style.FramePadding.x * 6.0f + style.ItemSpacing.x * 2.0f;

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(name.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("Material");
        ImGui::SameLine((std::max)(ImGui::GetCursorPosX(), ImGui::GetWindowContentRegionMax().x - buttonsWidth));

        const bool revertible = m_material && !EqualMaterials(*m_material, m_featureBaseline);
        ImGui::BeginDisabled(!revertible);

        if(ImGui::SmallButton("Revert"))
        {
            // The values the material had when this panel opened it; the change saves like any other edit.
            *m_material = m_featureBaseline;
            ++m_texturePickerGeneration;
            DismissTexturePicker();
        }

        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Restore the values this material had when it was opened (they are saved again).");
        ImGui::SameLine();

        if(ImGui::SmallButton("Locate"))
        {
            m_locateRequested = true;
        }

        ImGui::SetItemTooltip("Show this material in the Asset Browser.");
        ImGui::SameLine();

        if(ImGui::SmallButton("..."))
        {
            ImGui::OpenPopup("MaterialDetailsMenu");
        }

        if(ImGui::BeginPopup("MaterialDetailsMenu"))
        {
            if(ImGui::MenuItem("Refresh"))
            {
                m_refreshRequested = true;
            }

            ImGui::SetItemTooltip("Read the material file again (asks first if there are unsaved changes).");

            if(ImGui::MenuItem("Copy asset reference"))
            {
                ImGui::SetClipboardText(m_record->id.ToReference().c_str());
            }

            ImGui::EndPopup();
        }

        ImGui::TextDisabled("%s", path.c_str());
    }

    if(m_material)
    {
        switch(m_persistenceState)
        {
        case PersistenceState::Saved:
            ImGui::TextColored(ImVec4(0.55f, 0.77f, 0.54f, 1.0f), "Saved");
            break;
        case PersistenceState::Waiting:
            ImGui::TextColored(ImVec4(0.88f, 0.66f, 0.35f, 1.0f), "Unsaved");
            break;
        case PersistenceState::Saving:
            ImGui::TextUnformatted("Saving...");
            break;
        case PersistenceState::Failed:
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "Save failed - working values retained");
            ImGui::SameLine();

            if(ImGui::SmallButton("Retry"))
            {
                Save(paths, registry);
            }

            break;
        }
    }

    if(!m_status.empty())
    {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", m_status.c_str());
        ImGui::PopTextWrapPos();
    }

    if(m_material)
    {
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##SearchProperties", "Search properties", m_search.data(), m_search.size());
        ImGui::Separator();
    }
}

std::string MaterialDetailsPanel::CategoryNote(std::string_view category) const
{
    const MaterialAssetData& material = *m_material;
    const auto joined = [](const std::vector<std::string>& parts)
    {
        std::string text;

        for(const auto& part : parts)
        {
            text += text.empty() ? part : ", " + part;
        }

        return text;
    };

    if(category == NormalReliefCategory)
    {
        std::vector<std::string> parts;

        if(material.normalTexture)
        {
            parts.push_back("normal map");
        }

        if(material.surfaceDetailMode == SurfaceDetailMode::ParallaxOcclusion)
        {
            parts.push_back("POM");
        }
        else if(material.surfaceDetailMode == SurfaceDetailMode::GeometryWithParallaxFallback)
        {
            parts.push_back("displacement");
        }

        return parts.empty() ? "(flat)" : "(" + joined(parts) + ")";
    }

    if(category == PackingCategory)
    {
        std::vector<std::string> parts;

        if(material.armTexture)
        {
            parts.push_back("ARM");
        }

        if(material.aoTexture)
        {
            parts.push_back("AO");
        }

        if(material.uvTiling != Defaults.uvTiling)
        {
            char tiling[64];
            std::snprintf(tiling, sizeof(tiling), "UV tiling %g x %g", material.uvTiling[0], material.uvTiling[1]);
            parts.push_back(tiling);
        }

        return parts.empty() ? std::string() : "(" + joined(parts) + ")";
    }

    if(category == LayersCategory)
    {
        std::vector<std::string> on;

        if(material.coatWeight > 0.0f)
        {
            on.push_back("coat");
        }

        if(material.fuzzWeight > 0.0f)
        {
            on.push_back("fuzz");
        }

        if(material.thinFilmWeight > 0.0f)
        {
            on.push_back("film");
        }

        return on.empty() ? "(coat, fuzz, film off)" : "(" + joined(on) + ")";
    }

    if(category == SubsurfaceCategory)
    {
        if(material.subsurfaceWeight > 0.0f)
        {
            return material.thinWalled ? "(thin-walled subsurface)" : "(subsurface)";
        }

        return material.thinWalled ? "(thin-walled)" : "(off)";
    }

    if(category == OpacityCategory)
    {
        constexpr const char* modes[] = {"Opaque", "Masked", "Blend", "Additive"};
        const auto mode = static_cast<size_t>(material.opacityMode);
        std::string note = mode < std::size(modes) ? modes[mode] : "Opaque";
        return "(" + note + (material.twoSided ? ", two-sided)" : ")");
    }

    if(category == TransmissionCategory)
    {
        return material.transmissionWeight > 0.0f ? "(glass)" : "(off)";
    }

    if(category == EmissionCategory)
    {
        if(material.emissionLuminance <= 0.0f)
        {
            return "(off)";
        }

        char nits[48];
        std::snprintf(nits, sizeof(nits), "(%.0f nits)", material.emissionLuminance);
        return nits;
    }

    if(category == EngineCategory)
    {
        return "(vertex colour, decals, air)";
    }

    return {};
}

void MaterialDetailsPanel::DrawCategories(const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    (void)paths;
    (void)registry;

    struct Category
    {
        const char* name;
        bool defaultOpen;
        void (MaterialDetailsPanel::*draw)(PropertyRows&);
        bool inUse;
    };

    MaterialAssetData& material = *m_material;
    const bool layersInUse = material.coatWeight > 0.0f || material.fuzzWeight > 0.0f || material.thinFilmWeight > 0.0f;
    const Category categories[] = {
        {BaseCategory, true, &MaterialDetailsPanel::DrawBase, false},
        {SpecularCategory, true, &MaterialDetailsPanel::DrawSpecular, false},
        {NormalReliefCategory, true, nullptr, false},
        {PackingCategory, false, &MaterialDetailsPanel::DrawPackingMapping, false},
        {LayersCategory, false, &MaterialDetailsPanel::DrawLayers, layersInUse},
        {SubsurfaceCategory, false, &MaterialDetailsPanel::DrawSubsurface, material.subsurfaceWeight > 0.0f},
        {OpacityCategory, false, &MaterialDetailsPanel::DrawOpacity, material.opacityMode != MaterialOpacityMode::Opaque},
        {TransmissionCategory, false, &MaterialDetailsPanel::DrawTransmission, material.transmissionWeight > 0.0f},
        {EmissionCategory, false, &MaterialDetailsPanel::DrawEmission, material.emissionLuminance > 0.0f},
        {EngineCategory, false, &MaterialDetailsPanel::DrawEngine, false},
    };

    // Feature categories open when their feature turns on: once when the material is loaded, and whenever an edit turns
    // a weight on. The person can still close them.
    for(const Category& category : categories)
    {
        if(FeatureTurnedOn(category.name, category.inUse))
        {
            CategoryOpen(category.name, category.defaultOpen) = true;
        }
    }

    const std::string_view search(m_search.data());

    if(!ImGui::BeginChild("MaterialCategories", ImVec2(0.0f, 0.0f)))
    {
        ImGui::EndChild();
        return;
    }

    for(const Category& category : categories)
    {
        const auto drawBody = [&](PropertyRows& rows)
        {
            if(category.draw)
            {
                (this->*category.draw)(rows);
            }
            else
            {
                DrawNormalRelief(rows, paths, registry);
            }
        };

        if(!search.empty())
        {
            PropertyRows measure(search, true, category.name);
            drawBody(measure);

            if(!measure.Matched())
            {
                continue;
            }
        }

        bool& open = CategoryOpen(category.name, category.defaultOpen);
        ImGui::PushID(category.name);
        ImGui::SetNextItemOpen(open || !search.empty(), ImGuiCond_Always);
        const bool shown = ImGui::CollapsingHeader(category.name);

        if(search.empty())
        {
            open = shown;
        }

        if(!shown)
        {
            const std::string note = CategoryNote(category.name);

            if(!note.empty())
            {
                const ImVec2 minimum = ImGui::GetItemRectMin();
                const ImVec2 maximum = ImGui::GetItemRectMax();
                const float x = minimum.x + ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.x * 3.0f +
                    ImGui::CalcTextSize(category.name).x;
                const float y = minimum.y + (maximum.y - minimum.y - ImGui::GetFontSize()) * 0.5f;
                ImGui::GetWindowDrawList()->PushClipRect(minimum, maximum, true);
                ImGui::GetWindowDrawList()->AddText(ImVec2(x, y), ImGui::GetColorU32(ImGuiCol_TextDisabled), note.c_str());
                ImGui::GetWindowDrawList()->PopClipRect();
            }
        }
        else
        {
            PropertyRows rows(search, false, category.name);
            drawBody(rows);
            ImGui::Spacing();
        }

        ImGui::PopID();
    }

    ImGui::EndChild();
}

bool MaterialDetailsPanel::FeatureTurnedOn(std::string_view feature, bool inUse)
{
    // A feature absent from the map was off: one in use when the material loads counts as turned on.
    bool& wasInUse = m_featuresInUse[std::string(feature)];
    const bool turnedOn = inUse && !wasInUse;
    wasInUse = inUse;
    return turnedOn;
}

void MaterialDetailsPanel::DrawBase(PropertyRows& rows)
{
    MaterialAssetData& material = *m_material;
    const float slotWidth = ImGui::GetFrameHeight() * 4.0f;

    if(rows.Begin("Base color"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth(slotWidth));
        ColorInputControls::LinearColorEdit("##Base color", material.baseColor.data());
        ImGui::SameLine();
        DrawTextureSlot(TextureSlot::BaseColor, material.baseColorTexture, slotWidth - ImGui::GetFrameHeight() -
            ImGui::GetStyle().ItemSpacing.x * 2.0f);

        if(rows.Reset(Differs(material.baseColor, Defaults.baseColor)))
        {
            material.baseColor = Defaults.baseColor;
        }
    }

    if(rows.Begin("Base weight"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##Base weight", &material.baseWeight, 1, UnitIntervalDrag);

        if(rows.Reset(Differs(material.baseWeight, Defaults.baseWeight)))
        {
            material.baseWeight = Defaults.baseWeight;
        }
    }

    if(rows.Begin("Metalness"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth(slotWidth));
        InspectorDragFloats("##Metalness", &material.metallic, 1, UnitIntervalDrag);
        ImGui::SameLine();
        DrawTextureSlot(TextureSlot::Metallic, material.metallicTexture, slotWidth - ImGui::GetFrameHeight() -
            ImGui::GetStyle().ItemSpacing.x * 2.0f);

        if(rows.Reset(Differs(material.metallic, Defaults.metallic)))
        {
            material.metallic = Defaults.metallic;
        }
    }

    if(rows.Begin("Diffuse roughness"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##Diffuse roughness", &material.diffuseRoughness, 1, UnitIntervalDrag);

        if(rows.Reset(Differs(material.diffuseRoughness, Defaults.diffuseRoughness)))
        {
            material.diffuseRoughness = Defaults.diffuseRoughness;
        }
    }

    // The presets and the complex-IOR helper fill base_color and specular_color with F82-tint colors and make the base
    // fully metallic. They are conveniences: nothing about the choice is stored.
    if(rows.Begin("Metal preset"))
    {
        const float buttonWidth = ImGui::CalcTextSize("From n, k...").x + ImGui::GetStyle().FramePadding.x * 2.0f;
        ImGui::SetNextItemWidth(rows.ValueWidth(buttonWidth + ImGui::GetStyle().ItemSpacing.x));

        if(ImGui::BeginCombo("##Metal preset", "Choose..."))
        {
            for(const auto& preset : OpenPBRMaterialParameters::MetalPresets)
            {
                const std::string name(preset.name);

                if(ImGui::Selectable(name.c_str()))
                {
                    material.baseColor = preset.baseColor;
                    material.specularColor = preset.edgeTint;
                    material.metallic = 1.0f;
                }
            }

            ImGui::EndCombo();
        }

        ImGui::SameLine();

        if(ImGui::Button("From n, k..."))
        {
            ImGui::OpenPopup("MetalFromComplexIor");
        }

        if(ImGui::BeginPopup("MetalFromComplexIor"))
        {
            constexpr InspectorDragSpec complexIorDrag{0.01f, 0.0f, 20.0f, false, "%.3f"};
            InspectorDragFloats("n (R, G, B)", m_metalComplexIorN.data(), 3, complexIorDrag);
            InspectorDragFloats("k (R, G, B)", m_metalComplexIorK.data(), 3, complexIorDrag);

            if(ImGui::Button("Apply"))
            {
                const OpenPBRMaterialParameters::MetalColors colors =
                    OpenPBRMaterialParameters::MetalColorsFromComplexIor(m_metalComplexIorN, m_metalComplexIorK);
                material.baseColor = colors.baseColor;
                material.specularColor = colors.edgeTint;
                material.metallic = 1.0f;
                ImGui::CloseCurrentPopup();
            }

            ImGui::EndPopup();
        }
    }
}

void MaterialDetailsPanel::DrawSpecular(PropertyRows& rows)
{
    MaterialAssetData& material = *m_material;
    const float slotWidth = ImGui::GetFrameHeight() * 4.0f;
    const float nameWidth = slotWidth - ImGui::GetFrameHeight() - ImGui::GetStyle().ItemSpacing.x * 2.0f;

    if(rows.Begin("Roughness"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth(slotWidth));
        InspectorDragFloats("##Roughness", &material.roughness, 1, UnitIntervalDrag);
        ImGui::SameLine();
        DrawTextureSlot(TextureSlot::Roughness, material.roughnessTexture, nameWidth);

        if(rows.Reset(Differs(material.roughness, Defaults.roughness)))
        {
            material.roughness = Defaults.roughness;
        }
    }

    if(rows.Begin("IOR"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());

        if(InspectorDragFloats("##IOR", &material.ior, 1, IorDrag) != InspectorDragResult::Idle)
        {
            material.ior = (std::max)(material.ior, (std::numeric_limits<float>::min)());
        }

        if(rows.Reset(Differs(material.ior, Defaults.ior)))
        {
            material.ior = Defaults.ior;
        }
    }

    if(rows.Begin("Specular weight"))
    {
        // specular_weight may exceed 1: it scales the normal-incidence reflectivity, which the shaders clamp to 1.
        constexpr InspectorDragSpec specularWeightDrag{0.005f, 0.0f, 2.0f, false, "%.4f"};
        ImGui::SetNextItemWidth(rows.ValueWidth(slotWidth));

        if(InspectorDragFloats("##Specular weight", &material.specularWeight, 1, specularWeightDrag) !=
           InspectorDragResult::Idle)
        {
            material.specularWeight = (std::max)(material.specularWeight, 0.0f);
        }

        ImGui::SameLine();
        DrawTextureSlot(TextureSlot::Specular, material.specularTexture, nameWidth);
        ImGui::SetItemTooltip("Specular map: RGB x Specular color, A x Specular weight.");

        if(rows.Reset(Differs(material.specularWeight, Defaults.specularWeight)))
        {
            material.specularWeight = Defaults.specularWeight;
        }
    }

    if(rows.Begin("Specular color"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        ColorInputControls::LinearColorEdit("##Specular color", material.specularColor.data());

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Tints the dielectric highlight. On metals it is the edge color near grazing angles.");
        }

        if(rows.Reset(Differs(material.specularColor, Defaults.specularColor)))
        {
            material.specularColor = Defaults.specularColor;
        }
    }

    if(rows.Begin("Anisotropy"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth(slotWidth));
        InspectorDragFloats("##Anisotropy", &material.anisotropy, 1, UnitIntervalDrag);
        ImGui::SameLine();
        DrawTextureSlot(TextureSlot::Anisotropy, material.anisotropyTexture, nameWidth);
        ImGui::SetItemTooltip("Anisotropy map: RG direction, B x Anisotropy (path tracing).");

        if(rows.Reset(Differs(material.anisotropy, Defaults.anisotropy)))
        {
            material.anisotropy = Defaults.anisotropy;
        }
    }

    if(rows.Begin("Anisotropy rotation"))
    {
        constexpr InspectorDragSpec rotationDrag{0.5f, -180.0f, 180.0f, false, "%.1f deg"};
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##Anisotropy rotation", &material.anisotropyRotationDegrees, 1, rotationDrag);

        if(rows.Reset(Differs(material.anisotropyRotationDegrees, Defaults.anisotropyRotationDegrees)))
        {
            material.anisotropyRotationDegrees = Defaults.anisotropyRotationDegrees;
        }
    }
}

void MaterialDetailsPanel::DrawNormalRelief(PropertyRows& rows, const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    (void)paths;
    (void)registry;
    MaterialAssetData& material = *m_material;
    const float nameWidth = ImGui::GetContentRegionAvail().x;

    if(rows.Begin("Normal map"))
    {
        DrawTextureSlot(TextureSlot::Normal, material.normalTexture, rows.ValueWidth(ImGui::GetFrameHeight()));
    }

    if(rows.Begin("Height map"))
    {
        DrawTextureSlot(TextureSlot::Height, material.heightTexture, rows.ValueWidth(ImGui::GetFrameHeight()));

        // Height maps stored at 8 bits step visibly once the relief is deep (256 levels over the height scale).
        constexpr float EightBitHeightLimit = 0.05f;

        if(material.surfaceDetailMode != SurfaceDetailMode::NormalOnly && material.heightTexture &&
           std::abs(material.heightScale) > EightBitHeightLimit)
        {
            const HeightPrecision precision = QueryHeightPrecision(*material.heightTexture);

            if(precision.known && !precision.sixteenBit)
            {
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "8-bit height over 5 cm: the relief shows %.1f mm steps.",
                    std::abs(material.heightScale) * 1000.0f / 255.0f);

                if(precision.sixteenBitSource)
                {
                    if(ImGui::Button("Use 16-bit height"))
                    {
                        m_sixteenBitHeightRequest = precision.path;
                    }

                    ImGui::SetItemTooltip("Saves the height texture's import as R16 (2 bytes per texel) and refreshes the "
                        "materials using it.");
                }
                else
                {
                    PropertyRows::Note("The height image is 8-bit: export it as a 16-bit PNG or DDS for finer steps.");
                }
            }
        }
    }

    if(rows.Begin("Surface detail"))
    {
        int detail = static_cast<int>(material.surfaceDetailMode);
        ImGui::SetNextItemWidth(rows.ValueWidth());

        if(ImGui::Combo("##Surface detail", &detail, "NormalOnly\0ParallaxOcclusion\0GeometryWithParallaxFallback\0"))
        {
            const bool enteringParallax = material.surfaceDetailMode == SurfaceDetailMode::NormalOnly &&
                static_cast<SurfaceDetailMode>(detail) != SurfaceDetailMode::NormalOnly;
            material.surfaceDetailMode = static_cast<SurfaceDetailMode>(detail);

            // A coat over parallax relief defaults to following the base normal (the smooth normal reads as a flat sheet
            // of glass over the relief; POM report decision 4). The Layers section can set it back.
            if(enteringParallax)
            {
                material.coatFollowsBaseNormal = true;
            }
        }

        if(rows.Reset(Differs(material.surfaceDetailMode, Defaults.surfaceDetailMode)))
        {
            material.surfaceDetailMode = Defaults.surfaceDetailMode;
        }
    }

    constexpr InspectorDragSpec heightDrag{0.001f};

    if(rows.Begin("Height scale"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##Height scale", &material.heightScale, 1, heightDrag);

        if(rows.Reset(Differs(material.heightScale, Defaults.heightScale)))
        {
            material.heightScale = Defaults.heightScale;
        }
    }

    if(rows.Begin("Height bias"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##Height bias", &material.heightBias, 1, heightDrag);

        if(rows.Reset(Differs(material.heightBias, Defaults.heightBias)))
        {
            material.heightBias = Defaults.heightBias;
        }

        // The relief spans heightBias to heightBias + heightScale, 0 being the mesh surface. Only the part below the
        // surface gets a depth offset (SurfaceDetail.hlsli SurfaceDetailWorldOffset).
        const float reliefTop = (std::max)(material.heightBias, material.heightBias + material.heightScale);

        if(material.surfaceDetailMode != SurfaceDetailMode::NormalOnly && reliefTop > 0.0f)
        {
            PropertyRows::Note("Relief above the mesh surface gets no depth offset (contact, shadows and fog see the flat "
                "surface there). Height bias = -Height scale puts the whole relief below the surface.");
        }
    }

    if(material.surfaceDetailMode != SurfaceDetailMode::NormalOnly)
    {
        if(rows.Begin("Clip silhouettes"))
        {
            ImGui::Checkbox("##Clip silhouettes", &material.parallaxSilhouette);
            ImGui::SetItemTooltip("The relief cuts the mesh's outline where the surface ends or turns sharply (box edges, "
                "the border of a plane). Turn off for meshes laid side by side, whose shared borders would show gaps.");

            if(rows.Reset(Differs(material.parallaxSilhouette, Defaults.parallaxSilhouette)))
            {
                material.parallaxSilhouette = Defaults.parallaxSilhouette;
            }
        }

        if(rows.Begin("Wall texture"))
        {
            int wallTexture = static_cast<int>(material.wallTexture);
            ImGui::SetNextItemWidth(rows.ValueWidth());

            if(ImGui::Combo("##Wall texture", &wallTexture, "Off (stretched)\0Raised side\0Lower side\0Split\0"))
            {
                material.wallTexture = static_cast<MaterialWallTexture>(wallTexture);
            }

            ImGui::SetItemTooltip("Where the texture on steep relief walls comes from, instead of the edge smeared down the "
                "wall. Raised side: the raised surface's texture continues over its edge (bricks, tiles, grates, carved "
                "grooves). Lower side: the lower surface's texture rises up the wall (thin raised details such as rivets, "
                "welds, wires or embossed text). Split: the top half from the raised side, the bottom half from the lower "
                "side.");

            if(rows.Reset(Differs(material.wallTexture, Defaults.wallTexture)))
            {
                material.wallTexture = Defaults.wallTexture;
            }
        }
    }

    if(material.surfaceDetailMode == SurfaceDetailMode::GeometryWithParallaxFallback)
    {
        DrawDisplacementGeometry(rows);
    }

    (void)nameWidth;
}

void MaterialDetailsPanel::DrawDisplacementGeometry(PropertyRows& rows)
{
    using Geometry = MaterialDisplacementGeometry;
    Geometry& geometry = m_material->displacementGeometry;
    const Geometry defaults{};
    // Kept with the other sections' open states: a local reset to true every frame forced the header open again.
    bool& open = CategoryOpen("Normal & relief/Displacement geometry", true);

    if(!rows.BeginSection("Displacement geometry", open))
    {
        return;
    }

    if(rows.Begin("Force POM"))
    {
        ImGui::Checkbox("##Force POM", &geometry.forceParallax);
        ImGui::SetItemTooltip("Renders with parallax occlusion mapping only: no displaced geometry, also in ray tracing.");

        if(rows.Reset(Differs(geometry.forceParallax, defaults.forceParallax)))
        {
            geometry.forceParallax = defaults.forceParallax;
        }
    }

    constexpr InspectorDragSpec scaleDrag{0.01f, Geometry::MinimumScale, Geometry::MaximumScale, true, "%.2fx"};
    constexpr InspectorDragSpec morphDrag{0.01f, Geometry::MinimumMorphSmoothness, Geometry::MaximumMorphSmoothness, true,
        "%.2f"};
    const auto clampScale = [](float& value, float minimum, float maximum)
    {
        value = std::isfinite(value) ? std::clamp(value, minimum, maximum) : 1.0f;
    };
    const auto scaleRow = [&](const char* label, float& value, float defaultValue, const InspectorDragSpec& spec,
        float minimum, float maximum, const char* tooltip)
    {
        if(!rows.Begin(label))
        {
            return;
        }

        ImGui::BeginDisabled(geometry.forceParallax);
        ImGui::SetNextItemWidth(rows.ValueWidth());
        const std::string id = std::string("##") + label;

        if(InspectorDragFloats(id.c_str(), &value, 1, spec) != InspectorDragResult::Idle)
        {
            clampScale(value, minimum, maximum);
        }

        ImGui::SetItemTooltip("%s", tooltip);
        ImGui::EndDisabled();

        if(rows.Reset(Differs(value, defaultValue)))
        {
            value = defaultValue;
        }
    };

    scaleRow("Detail", geometry.detail, defaults.detail, scaleDrag, Geometry::MinimumScale, Geometry::MaximumScale,
        "Smaller triangles near the camera: 2x halves their edges (never below 3 pixels; the project's displacement "
        "quality sets the base size).");
    scaleRow("Geometry range", geometry.geometryRange, defaults.geometryRange, scaleDrag, Geometry::MinimumScale,
        Geometry::MaximumScale, "How far displaced geometry reaches before parallax mapping takes over: 2x reaches twice "
        "as far.");
    scaleRow("RT detail", geometry.rayDetail, defaults.rayDetail, scaleDrag, Geometry::MinimumScale, Geometry::MaximumScale,
        "The density of the mesh that rays trace (shadows, reflections, path tracing): 2x halves its 3 cm edges. Capped "
        "at 256k triangles per mesh and by the project's ray tracing budget.");
    scaleRow("Morph smoothness", geometry.morphSmoothness, defaults.morphSmoothness, morphDrag,
        Geometry::MinimumMorphSmoothness, Geometry::MaximumMorphSmoothness, "How gradually new detail grows in as the "
        "camera approaches: 2 spreads it over four times the distance (softer, slightly more triangles in motion).");

    if(rows.Begin("Fade at UV seams"))
    {
        ImGui::BeginDisabled(geometry.forceParallax);
        ImGui::Checkbox("##Fade at UV seams", &geometry.seamFade);
        ImGui::SetItemTooltip("Flattens the relief to the mesh surface along UV seams, for height maps that do not match "
            "across them. Off: both sides take the higher height, so seams never crack.");
        ImGui::EndDisabled();

        if(rows.Reset(Differs(geometry.seamFade, defaults.seamFade)))
        {
            geometry.seamFade = defaults.seamFade;
        }
    }

    if(rows.Begin("Fade at open edges"))
    {
        ImGui::BeginDisabled(geometry.forceParallax);
        ImGui::Checkbox("##Fade at open edges", &geometry.openEdgeFade);
        ImGui::SetItemTooltip("Flattens the relief to the mesh surface along the mesh's open edges, so it meets what lies "
            "beside the mesh. Off for meshes whose borders should keep their relief.");
        ImGui::EndDisabled();

        if(rows.Reset(Differs(geometry.openEdgeFade, defaults.openEdgeFade)))
        {
            geometry.openEdgeFade = defaults.openEdgeFade;
        }
    }

    rows.EndSection();
}

void MaterialDetailsPanel::DrawPackingMapping(PropertyRows& rows)
{
    MaterialAssetData& material = *m_material;

    if(rows.Begin("ARM map"))
    {
        DrawTextureSlot(TextureSlot::ARM, material.armTexture, rows.ValueWidth(ImGui::GetFrameHeight()));
        ImGui::SetItemTooltip("Packed R ambient occlusion, G roughness, B metalness.");
    }

    if(rows.Begin("Prefer ARM"))
    {
        ImGui::Checkbox("##Prefer ARM", &material.preferARM);
        ImGui::SetItemTooltip("With both an ARM map and separate maps, read occlusion, roughness and metalness from the "
            "ARM map.");

        if(rows.Reset(Differs(material.preferARM, Defaults.preferARM)))
        {
            material.preferARM = Defaults.preferARM;
        }
    }

    if(rows.Begin("AO map"))
    {
        DrawTextureSlot(TextureSlot::AO, material.aoTexture, rows.ValueWidth(ImGui::GetFrameHeight()));
        PropertyRows::Note("Legacy lighting always applies the AO map.");
    }

    if(rows.Begin("PT AO diffuse"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##PT AO diffuse", &material.aoDiffuse, 1, UnitIntervalDrag);
        ImGui::SetItemTooltip("AO in path tracing, diffuse. Path tracing computes occlusion itself; this lets a baked AO "
            "map add small-scale occlusion the geometry lacks. 0 is OpenPBR's behaviour.");

        if(rows.Reset(Differs(material.aoDiffuse, Defaults.aoDiffuse)))
        {
            material.aoDiffuse = Defaults.aoDiffuse;
        }
    }

    if(rows.Begin("PT AO specular"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##PT AO specular", &material.aoSpecularWeight, 1, UnitIntervalDrag);
        ImGui::SetItemTooltip("AO in path tracing, specular. 0 is OpenPBR's behaviour.");

        if(rows.Reset(Differs(material.aoSpecularWeight, Defaults.aoSpecularWeight)))
        {
            material.aoSpecularWeight = Defaults.aoSpecularWeight;
        }
    }

    // Engine extension (OpenPBR leaves texture mapping to the host): one UV transform for every texture of the material.
    constexpr InspectorDragSpec tilingDrag{0.01f};

    if(rows.Begin("UV tiling"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##UV tiling", material.uvTiling.data(), 2, tilingDrag);
        ImGui::SetItemTooltip("How many times the textures repeat across the mesh's UV range (U, V). Applies to every "
            "texture of this material, in raster and path tracing; parallax relief keeps its height.");

        for(float& tiling : material.uvTiling)
        {
            // The serializer accepts positive tiling only (0 collapses every texel to one point; mirroring is not
            // supported).
            if(!(tiling >= 0.001f))
            {
                tiling = 0.001f;
            }
        }

        if(rows.Reset(Differs(material.uvTiling, Defaults.uvTiling)))
        {
            material.uvTiling = Defaults.uvTiling;
        }
    }

    if(rows.Begin("UV offset"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##UV offset", material.uvOffset.data(), 2, tilingDrag);
        ImGui::SetItemTooltip("Shifts the textures across the surface, in texture repeats (U, V).");

        if(rows.Reset(Differs(material.uvOffset, Defaults.uvOffset)))
        {
            material.uvOffset = Defaults.uvOffset;
        }
    }
}

void MaterialDetailsPanel::DrawLayers(PropertyRows& rows)
{
    MaterialAssetData& material = *m_material;

    if(rows.Begin("Layers map"))
    {
        DrawTextureSlot(TextureSlot::Layers, material.layersTexture, rows.ValueWidth(ImGui::GetFrameHeight()));
        ImGui::SetItemTooltip("R x Coat weight, G x Coat roughness, B x Fuzz weight, A x Film thickness (path tracing).");
    }

    const auto weightRow = [&](const char* label, float& value, float defaultValue)
    {
        if(rows.Begin(label))
        {
            ImGui::SetNextItemWidth(rows.ValueWidth());
            const std::string id = std::string("##") + label;
            InspectorDragFloats(id.c_str(), &value, 1, UnitIntervalDrag);

            if(rows.Reset(Differs(value, defaultValue)))
            {
                value = defaultValue;
            }
        }
    };
    const auto colorRow = [&](const char* label, std::array<float, 3>& value, const std::array<float, 3>& defaultValue)
    {
        if(rows.Begin(label))
        {
            ImGui::SetNextItemWidth(rows.ValueWidth());
            const std::string id = std::string("##") + label;
            ColorInputControls::LinearColorEdit(id.c_str(), value.data());

            if(rows.Reset(Differs(value, defaultValue)))
            {
                value = defaultValue;
            }
        }
    };
    const auto iorRow = [&](const char* label, float& value, float defaultValue)
    {
        if(rows.Begin(label))
        {
            ImGui::SetNextItemWidth(rows.ValueWidth());
            const std::string id = std::string("##") + label;

            if(InspectorDragFloats(id.c_str(), &value, 1, IorDrag) != InspectorDragResult::Idle)
            {
                value = (std::max)(value, (std::numeric_limits<float>::min)());
            }

            if(rows.Reset(Differs(value, defaultValue)))
            {
                value = defaultValue;
            }
        }
    };

    bool& coatOpen = CategoryOpen("Layers/Coat", false);

    if(!rows.Measuring() && FeatureTurnedOn("Layers/Coat", material.coatWeight > 0.0f))
    {
        coatOpen = true;
    }

    if(rows.BeginSection("Coat", coatOpen))
    {
        weightRow("Weight", material.coatWeight, Defaults.coatWeight);
        colorRow("Color", material.coatColor, Defaults.coatColor);
        weightRow("Roughness", material.coatRoughness, Defaults.coatRoughness);
        iorRow("IOR", material.coatIor, Defaults.coatIor);
        weightRow("Darkening", material.coatDarkening, Defaults.coatDarkening);

        if(rows.Begin("Coat normal"))
        {
            int coatNormal = material.coatFollowsBaseNormal ? 1 : 0;
            ImGui::SetNextItemWidth(rows.ValueWidth());

            if(ImGui::Combo("##Coat normal", &coatNormal, "Smooth\0Same as base\0"))
            {
                material.coatFollowsBaseNormal = coatNormal == 1;
            }

            if(rows.Reset(Differs(material.coatFollowsBaseNormal, Defaults.coatFollowsBaseNormal)))
            {
                material.coatFollowsBaseNormal = Defaults.coatFollowsBaseNormal;
            }
        }

        if(rows.Begin("Tint by base texture"))
        {
            ImGui::Checkbox("##Tint coat", &material.coatTintByBaseTexture);
            ImGui::SetItemTooltip("Engine option: multiplies Color by the base color texture. Off is pure OpenPBR.");

            if(rows.Reset(Differs(material.coatTintByBaseTexture, Defaults.coatTintByBaseTexture)))
            {
                material.coatTintByBaseTexture = Defaults.coatTintByBaseTexture;
            }
        }

        rows.EndSection();
    }

    bool& fuzzOpen = CategoryOpen("Layers/Fuzz", false);

    if(!rows.Measuring() && FeatureTurnedOn("Layers/Fuzz", material.fuzzWeight > 0.0f))
    {
        fuzzOpen = true;
    }

    if(rows.BeginSection("Fuzz", fuzzOpen))
    {
        weightRow("Weight", material.fuzzWeight, Defaults.fuzzWeight);
        colorRow("Color", material.fuzzColor, Defaults.fuzzColor);
        weightRow("Roughness", material.fuzzRoughness, Defaults.fuzzRoughness);

        if(rows.Begin("Tint by base texture"))
        {
            ImGui::Checkbox("##Tint fuzz", &material.fuzzTintByBaseTexture);
            ImGui::SetItemTooltip("Engine option: multiplies Color by the base color texture. Off is pure OpenPBR.");

            if(rows.Reset(Differs(material.fuzzTintByBaseTexture, Defaults.fuzzTintByBaseTexture)))
            {
                material.fuzzTintByBaseTexture = Defaults.fuzzTintByBaseTexture;
            }
        }

        rows.EndSection();
    }

    bool& filmOpen = CategoryOpen("Layers/Thin film", false);

    if(!rows.Measuring() && FeatureTurnedOn("Layers/Thin film", material.thinFilmWeight > 0.0f))
    {
        filmOpen = true;
    }

    if(rows.BeginSection("Thin film", filmOpen))
    {
        weightRow("Weight", material.thinFilmWeight, Defaults.thinFilmWeight);

        if(rows.Begin("Thickness"))
        {
            constexpr InspectorDragSpec thicknessDrag{0.005f, 0.0f, 2.0f, false, "%.3f um"};
            ImGui::SetNextItemWidth(rows.ValueWidth());

            if(InspectorDragFloats("##Thickness", &material.thinFilmThickness, 1, thicknessDrag) != InspectorDragResult::Idle)
            {
                material.thinFilmThickness = (std::max)(material.thinFilmThickness, 0.0f);
            }

            if(rows.Reset(Differs(material.thinFilmThickness, Defaults.thinFilmThickness)))
            {
                material.thinFilmThickness = Defaults.thinFilmThickness;
            }
        }

        iorRow("IOR", material.thinFilmIor, Defaults.thinFilmIor);
        rows.EndSection();
    }
}

void MaterialDetailsPanel::DrawSubsurface(PropertyRows& rows)
{
    MaterialAssetData& material = *m_material;
    constexpr InspectorDragSpec anisotropyDrag{0.005f, -1.0f, 1.0f, true, "%.3f"};

    // OpenPBR geometry_thin_walled: shared by glass (no refraction offset) and subsurface (thin translucent sheet).
    if(rows.Begin("Thin-walled"))
    {
        ImGui::Checkbox("##Thin-walled", &material.thinWalled);
        ImGui::SetItemTooltip("OpenPBR geometry_thin_walled: a sheet with no inside. Glass: windows, shopfronts, bottles "
            "modelled as one shell, with no refraction offset. Subsurface: leaves, paper, fabric and awnings that light "
            "shines through.");

        if(rows.Reset(Differs(material.thinWalled, Defaults.thinWalled)))
        {
            material.thinWalled = Defaults.thinWalled;
        }
    }

    if(rows.Begin("Preset"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());

        if(ImGui::BeginCombo("##Subsurface preset", "Choose..."))
        {
            for(const SubsurfacePreset& preset : SubsurfacePresets)
            {
                if(ImGui::Selectable(preset.name))
                {
                    if(preset.setsBaseColor)
                    {
                        material.baseColor = preset.baseColor;
                    }

                    material.subsurfaceWeight = preset.weight;
                    material.subsurfaceColor = preset.color;
                    material.subsurfaceAnisotropy = preset.anisotropy;
                    material.subsurfaceTintByBaseTexture = true;
                    material.thinWalled = true;
                }
            }

            ImGui::EndCombo();
        }

        ImGui::SetItemTooltip("Fills thin-walled translucency starting values (tune by eye). Nothing about the choice is "
            "stored.");
    }

    if(rows.Begin("Weight"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##Subsurface weight", &material.subsurfaceWeight, 1, UnitIntervalDrag);
        ImGui::SetItemTooltip("OpenPBR subsurface_weight. Thin-walled: the share of the diffuse base that scatters "
            "through the sheet. Not thin-walled: blends the diffuse color toward Color (volumetric subsurface is future "
            "work).");

        if(rows.Reset(Differs(material.subsurfaceWeight, Defaults.subsurfaceWeight)))
        {
            material.subsurfaceWeight = Defaults.subsurfaceWeight;
        }
    }

    if(rows.Begin("Color"))
    {
        const float slotWidth = ImGui::GetFrameHeight() * 4.0f;
        ImGui::SetNextItemWidth(rows.ValueWidth(slotWidth));
        ColorInputControls::LinearColorEdit("##Subsurface color", material.subsurfaceColor.data());
        ImGui::SameLine();
        DrawTextureSlot(TextureSlot::Subsurface, material.subsurfaceTexture, slotWidth - ImGui::GetFrameHeight() -
            ImGui::GetStyle().ItemSpacing.x * 2.0f);

        if(rows.Reset(Differs(material.subsurfaceColor, Defaults.subsurfaceColor)))
        {
            material.subsurfaceColor = Defaults.subsurfaceColor;
        }
    }

    if(rows.Begin("Anisotropy"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##Subsurface anisotropy", &material.subsurfaceAnisotropy, 1, anisotropyDrag);
        ImGui::SetItemTooltip("Share sent through the surface: -1 all reflected, 0 half, +1 all transmitted.");

        if(rows.Reset(Differs(material.subsurfaceAnisotropy, Defaults.subsurfaceAnisotropy)))
        {
            material.subsurfaceAnisotropy = Defaults.subsurfaceAnisotropy;
        }
    }

    if(rows.Begin("Radius"))
    {
        ImGui::BeginDisabled();
        float radius = material.subsurfaceRadius;
        std::array<float, 3> radiusScale = material.subsurfaceRadiusScale;
        ImGui::SetNextItemWidth(rows.ValueWidth() * 0.3f);
        ImGui::DragFloat("##Radius", &radius);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(rows.ValueWidth());
        ImGui::DragFloat3("##Radius scale", radiusScale.data());
        ImGui::EndDisabled();
        PropertyRows::Note("Radius is used when Thin-walled is off; volumetric subsurface is future work.");
    }

    if(rows.Begin("Tint by base texture"))
    {
        ImGui::Checkbox("##Subsurface tint", &material.subsurfaceTintByBaseTexture);
        ImGui::SetItemTooltip("Engine option: multiplies Color by the base color texture (leaf veins, printed paper). Off "
            "is pure OpenPBR.");

        if(rows.Reset(Differs(material.subsurfaceTintByBaseTexture, Defaults.subsurfaceTintByBaseTexture)))
        {
            material.subsurfaceTintByBaseTexture = Defaults.subsurfaceTintByBaseTexture;
        }
    }

    if(!rows.Measuring() && material.subsurfaceWeight > 0.0f && material.transmissionWeight > 0.0f && !rows.Searching())
    {
        PropertyRows::Note("Subsurface is ignored: the material has transmission (glass).");
    }
}

void MaterialDetailsPanel::DrawOpacity(PropertyRows& rows)
{
    MaterialAssetData& material = *m_material;

    if(rows.Begin("Opacity mode"))
    {
        const float slotWidth = ImGui::GetFrameHeight() * 4.0f;
        int opacityMode = static_cast<int>(material.opacityMode);
        ImGui::SetNextItemWidth(rows.ValueWidth(slotWidth));

        if(ImGui::Combo("##Opacity mode", &opacityMode, "Opaque\0Masked\0Blend\0Additive (non-OpenPBR)\0"))
        {
            const bool enteringMasked = material.opacityMode == MaterialOpacityMode::Opaque &&
                static_cast<MaterialOpacityMode>(opacityMode) == MaterialOpacityMode::Masked;
            material.opacityMode = static_cast<MaterialOpacityMode>(opacityMode);

            // Leaves and fences are seen from both sides, so a newly masked material starts two-sided.
            if(enteringMasked)
            {
                material.twoSided = true;
            }
        }

        ImGui::SetItemTooltip("Masked: opacity below the cutoff is a hole (leaves, fences, grates). Blend: opacity is "
            "OpenPBR's coverage blend (dirty sheets, holograms, decals). Additive (Engine extension, not OpenPBR): adds the "
            "emission only, with no coverage (beams, glows). Blend and Additive draw in the forward pass. Mode, Two-sided "
            "and Solid for air apply to the scene when the material is saved.");
        ImGui::SameLine();
        DrawTextureSlot(TextureSlot::Opacity, material.opacityTexture, slotWidth - ImGui::GetFrameHeight() -
            ImGui::GetStyle().ItemSpacing.x * 2.0f);

        if(rows.Reset(Differs(material.opacityMode, Defaults.opacityMode)))
        {
            material.opacityMode = Defaults.opacityMode;
        }

        const bool coverage = material.opacityMode == MaterialOpacityMode::Masked ||
            material.opacityMode == MaterialOpacityMode::Blend;

        if(coverage && !material.opacityTexture)
        {
            PropertyRows::Note(material.baseColorTexture ? "No opacity map: opacity comes from the base color texture's "
                "alpha." : "No opacity map and no base color texture: opacity is Geometry opacity alone.");
        }
    }

    const bool coverageOpacity = material.opacityMode == MaterialOpacityMode::Masked ||
        material.opacityMode == MaterialOpacityMode::Blend;

    if(material.opacityMode == MaterialOpacityMode::Masked && rows.Begin("Opacity cutoff"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##Opacity cutoff", &material.opacityCutoff, 1, UnitIntervalDrag);

        if(rows.Reset(Differs(material.opacityCutoff, Defaults.opacityCutoff)))
        {
            material.opacityCutoff = Defaults.opacityCutoff;
        }
    }

    if(material.opacityMode == MaterialOpacityMode::Masked && rows.Begin("Distant cutout"))
    {
        int distantCutout = static_cast<int>(material.distantCutout);
        ImGui::SetNextItemWidth(rows.ValueWidth());

        if(ImGui::Combo("##Distant cutout", &distantCutout, "Dithered\0Dithered late\0Fixed\0"))
        {
            material.distantCutout = static_cast<MaterialDistantCutout>(distantCutout);
        }

        ImGui::SetItemTooltip("The alpha test far away, with DLSS. Dithered: once many texels share a pixel the cutoff "
            "turns to noise DLSS blends, so thin strands (chain-link fences) keep their density. Dithered late: the same, "
            "from further away. Fixed: the cutoff at every distance (foliage: small leaves stay solid instead of grainy).");

        if(rows.Reset(Differs(material.distantCutout, Defaults.distantCutout)))
        {
            material.distantCutout = Defaults.distantCutout;
        }
    }

    if(coverageOpacity && rows.Begin("Geometry opacity"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##Geometry opacity", &material.geometryOpacity, 1, UnitIntervalDrag);
        ImGui::SetItemTooltip("Multiplies the opacity texture (OpenPBR geometry_opacity).");

        if(rows.Reset(Differs(material.geometryOpacity, Defaults.geometryOpacity)))
        {
            material.geometryOpacity = Defaults.geometryOpacity;
        }
    }

    if(rows.Begin("Two-sided"))
    {
        if(IsThinTranslucent(material))
        {
            // A sheet light passes through is seen and lit from both sides, so the renderer always draws both faces.
            bool alwaysTwoSided = true;
            ImGui::BeginDisabled();
            ImGui::Checkbox("Required by thin-walled translucency##Two-sided", &alwaysTwoSided);
            ImGui::EndDisabled();
        }
        else
        {
            ImGui::Checkbox("##Two-sided", &material.twoSided);
            ImGui::SetItemTooltip("Draws back faces too (single-plane leaves, fences, cloth).");

            if(rows.Reset(Differs(material.twoSided, Defaults.twoSided)))
            {
                material.twoSided = Defaults.twoSided;
            }
        }
    }

    // The transparents' forward pass settings apply to Blend, Additive and glass only.
    if(MaterialRendersForward(material.opacityMode, material.transmissionWeight))
    {
        if(rows.Begin("Forward shadows"))
        {
            int shadowMode = static_cast<int>(material.shadowMode);
            ImGui::SetNextItemWidth(rows.ValueWidth());

            if(ImGui::Combo("##Forward shadows", &shadowMode, "None\0Cutout\0"))
            {
                material.shadowMode = static_cast<MaterialShadowMode>(shadowMode);
            }

            ImGui::SetItemTooltip("Cutout: opacity at or above the cutoff casts a solid shadow.");

            if(rows.Reset(Differs(material.shadowMode, Defaults.shadowMode)))
            {
                material.shadowMode = Defaults.shadowMode;
            }
        }

        if(rows.Begin("Render order"))
        {
            ImGui::SetNextItemWidth(rows.ValueWidth());
            ImGui::InputInt("##Render order", &material.renderOrder);
            ImGui::SetItemTooltip("Sorts transparent objects at the same distance (higher draws later, on top).");

            if(rows.Reset(Differs(material.renderOrder, Defaults.renderOrder)))
            {
                material.renderOrder = Defaults.renderOrder;
            }
        }

        if(rows.Begin("Pass order"))
        {
            int passOrder = static_cast<int>(material.passOrder);
            ImGui::SetNextItemWidth(rows.ValueWidth());

            if(ImGui::Combo("##Pass order", &passOrder, "Default\0After upscaling\0"))
            {
                material.passOrder = static_cast<MaterialPassOrder>(passOrder);
            }

            ImGui::SetItemTooltip("After upscaling: drawn at output resolution after DLSS (thin lines, wires).");

            if(rows.Reset(Differs(material.passOrder, Defaults.passOrder)))
            {
                material.passOrder = Defaults.passOrder;
            }
        }
    }
}

void MaterialDetailsPanel::DrawTransmission(PropertyRows& rows)
{
    MaterialAssetData& material = *m_material;

    if(rows.Begin("Weight"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        InspectorDragFloats("##Transmission weight", &material.transmissionWeight, 1, UnitIntervalDrag);
        ImGui::SetItemTooltip("OpenPBR transmission_weight: glass. Any transmission draws the material in the forward "
            "pass. The IOR and roughness are Specular's.");

        if(rows.Reset(Differs(material.transmissionWeight, Defaults.transmissionWeight)))
        {
            material.transmissionWeight = Defaults.transmissionWeight;
        }
    }

    if(rows.Begin("Color"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        ColorInputControls::LinearColorEdit("##Transmission color", material.transmissionColor.data());

        if(rows.Reset(Differs(material.transmissionColor, Defaults.transmissionColor)))
        {
            material.transmissionColor = Defaults.transmissionColor;
        }
    }

    if(rows.Begin("Depth"))
    {
        constexpr InspectorDragSpec depthDrag{0.1f, 0.0f, 1000.0f, false, "%.2f cm"};
        ImGui::SetNextItemWidth(rows.ValueWidth());

        if(InspectorDragFloats("##Transmission depth", &material.transmissionDepth, 1, depthDrag) != InspectorDragResult::Idle)
        {
            material.transmissionDepth = (std::max)(material.transmissionDepth, 0.0f);
        }

        ImGui::SetItemTooltip("OpenPBR transmission_depth: the distance at which the transmitted light takes the color. "
            "0 makes the color a constant tint.");

        if(rows.Reset(Differs(material.transmissionDepth, Defaults.transmissionDepth)))
        {
            material.transmissionDepth = Defaults.transmissionDepth;
        }
    }

    // Thin-walled is a Geometry setting (OpenPBR geometry_thin_walled), shown under Subsurface & thin-walled.
    if(!material.thinWalled)
    {
        if(rows.Begin("Thickness model"))
        {
            int refractionModel = static_cast<int>(material.refractionModel);
            ImGui::SetNextItemWidth(rows.ValueWidth());

            if(ImGui::Combo("##Thickness model", &refractionModel, "Box\0Sphere\0"))
            {
                material.refractionModel = static_cast<MaterialRefractionModel>(refractionModel);
            }

            ImGui::SetItemTooltip("How far light travels inside the object, for the refraction offset and the color: Box, "
                "a slab as thick as the object's smallest side; Sphere, a ball that wide.");

            if(rows.Reset(Differs(material.refractionModel, Defaults.refractionModel)))
            {
                material.refractionModel = Defaults.refractionModel;
            }
        }

        if(rows.Begin("Screen refraction"))
        {
            ImGui::Checkbox("##Screen refraction", &material.screenRefraction);
            ImGui::SetItemTooltip("Refract a copy of the screen behind the object. Off: blend over it (tint and absorption "
                "kept). In the path-traced modes the copy is taken before denoising, so refraction shows its noise.");

            if(rows.Reset(Differs(material.screenRefraction, Defaults.screenRefraction)))
            {
                material.screenRefraction = Defaults.screenRefraction;
            }
        }
    }

    if(rows.Begin("Path-traced"))
    {
        ImGui::Checkbox("##Path-traced transmission", &material.pathTracedTransmission);
        ImGui::SetItemTooltip("With the project's Path-traced transparency on (Path Tracing and Reference), the path "
            "tracer traces this glass: real refraction, absorption and tinted shadows. Otherwise the forward layer draws "
            "it.");

        if(rows.Reset(Differs(material.pathTracedTransmission, Defaults.pathTracedTransmission)))
        {
            material.pathTracedTransmission = Defaults.pathTracedTransmission;
        }
    }
}

void MaterialDetailsPanel::DrawEmission(PropertyRows& rows)
{
    MaterialAssetData& material = *m_material;

    if(rows.Begin("Luminance"))
    {
        constexpr InspectorDragSpec luminanceDrag{1.0f, 0.0f, 1.0e6f, false, "%.1f nits"};
        ImGui::SetNextItemWidth(rows.ValueWidth());

        if(InspectorDragFloats("##Luminance", &material.emissionLuminance, 1, luminanceDrag) != InspectorDragResult::Idle)
        {
            material.emissionLuminance = (std::max)(material.emissionLuminance, 0.0f);
        }

        ImGui::SetItemTooltip("OpenPBR emission_luminance in nits (cd/m2). The emission texture, when set, multiplies "
            "Color.");

        if(rows.Reset(Differs(material.emissionLuminance, Defaults.emissionLuminance)))
        {
            material.emissionLuminance = Defaults.emissionLuminance;
        }
    }

    // CS10/CS10c: the emission color's input mode (sRGB, Display P3, Rec.2020, Wavelength) and purity. The emission
    // texture stays sRGB; these apply to the color factor.
    ColorInputControls::Options colorOptions;

    if(rows.Begin("Color input"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        ColorInputControls::ModeCombo("##Color input", material.emissionColor.data(), material.emissionInput, colorOptions);
    }

    if(rows.Begin("Color"))
    {
        const float slotWidth = ImGui::GetFrameHeight() * 4.0f;
        ImGui::SetNextItemWidth(rows.ValueWidth(slotWidth));
        ColorInputControls::ColorWidget("##Emission color", material.emissionColor.data(), material.emissionInput,
            colorOptions);
        ImGui::SameLine();
        DrawTextureSlot(TextureSlot::Emission, material.emissionTexture, slotWidth - ImGui::GetFrameHeight() -
            ImGui::GetStyle().ItemSpacing.x * 2.0f);

        if(rows.Reset(Differs(material.emissionColor, Defaults.emissionColor) ||
            Differs(material.emissionInput, Defaults.emissionInput)))
        {
            material.emissionColor = Defaults.emissionColor;
            material.emissionInput = Defaults.emissionInput;
        }
    }

    if(rows.Begin("Purity"))
    {
        ImGui::SetNextItemWidth(rows.ValueWidth());
        ColorInputControls::PuritySlider("##Purity", material.emissionInput);
    }
}

void MaterialDetailsPanel::DrawEngine(PropertyRows& rows)
{
    MaterialAssetData& material = *m_material;
    bool& vertexColorOpen = CategoryOpen("Engine/Vertex color", true);

    if(rows.BeginSection("Vertex color", vertexColorOpen))
    {
        if(rows.Begin("Tint base color"))
        {
            ImGui::Checkbox("##Tint base color", &material.vertexColorTint);
            ImGui::SetItemTooltip("Engine option: multiplies the base color by the mesh's vertex color RGB. A mesh without "
                "vertex colors is white.");

            if(rows.Reset(Differs(material.vertexColorTint, Defaults.vertexColorTint)))
            {
                material.vertexColorTint = Defaults.vertexColorTint;
            }
        }

        constexpr const char* channels[] = {"Red channel", "Green channel", "Blue channel", "Alpha channel"};

        for(size_t channel = 0; channel < std::size(channels); ++channel)
        {
            if(!rows.Begin(channels[channel]))
            {
                continue;
            }

            ImGui::PushID(static_cast<int>(channel));
            int route = static_cast<int>(material.vertexColorRoutes[channel]);
            const float invertWidth = ImGui::CalcTextSize("Invert").x + ImGui::GetFrameHeight() +
                ImGui::GetStyle().ItemInnerSpacing.x + ImGui::GetStyle().ItemSpacing.x;
            ImGui::SetNextItemWidth(rows.ValueWidth(invertWidth));

            if(ImGui::Combo("##Route", &route,
                "None\0AO\0Roughness\0Coat weight\0Fuzz weight\0Specular weight\0Blend mask (reserved)\0Accumulation (R grime, G soot, B dust, A wet)\0"))
            {
                material.vertexColorRoutes[channel] = static_cast<MaterialVertexColorRoute>(route);
            }

            ImGui::SetItemTooltip("The value this channel multiplies: white keeps it, black removes it. AO reaches path "
                "tracing through the PT AO settings. Coat, fuzz and specular show in path tracing. A route scales a layer "
                "the material has; it cannot add one.");
            ImGui::SameLine();
            bool invert = material.vertexColorInverts[channel];

            if(ImGui::Checkbox("Invert", &invert))
            {
                material.vertexColorInverts[channel] = invert;
            }

            ImGui::SetItemTooltip("Uses 1 - channel, so an unpainted (white) mesh reads 0: for example, dry until painted.");
            const bool changed = material.vertexColorRoutes[channel] != Defaults.vertexColorRoutes[channel] ||
                material.vertexColorInverts[channel] != Defaults.vertexColorInverts[channel];

            if(rows.Reset(changed))
            {
                material.vertexColorRoutes[channel] = Defaults.vertexColorRoutes[channel];
                material.vertexColorInverts[channel] = Defaults.vertexColorInverts[channel];
            }

            ImGui::PopID();
        }

        rows.EndSection();
    }

    bool& decalsOpen = CategoryOpen("Engine/Decals", true);

    // Decal design DC3/DC7: the material's decal groups, porosity and accumulation, each automatic until the material
    // sets its own.
    if(rows.BeginSection("Decals & surface", decalsOpen))
    {
        const std::uint8_t automaticGroups = MaterialAutomaticDecalGroups(material.opacityMode, material.transmissionWeight,
            material.twoSided);
        bool automatic = !material.decalGroups.has_value();

        if(rows.Begin("Automatic decal groups"))
        {
            if(ImGui::Checkbox("##Automatic decal groups", &automatic))
            {
                material.decalGroups = automatic ? std::optional<std::uint8_t>{} : std::optional<std::uint8_t>{automaticGroups};
            }

            ImGui::SetItemTooltip("Automatic: transparent materials are Glass, masked two-sided materials (leaves, grass) are "
                "Foliage, and every other material is in every group except Glass and Foliage. A decal applies where its "
                "receiver groups and the material's share a group.");
        }

        if(rows.Begin("Decal groups"))
        {
            std::uint8_t groups = material.decalGroups ? *material.decalGroups : automaticGroups;
            ImGui::BeginDisabled(!material.decalGroups.has_value());
            ImGui::BeginGroup();

            for(unsigned int group = 0; group < MaterialDecalGroup::Count; ++group)
            {
                bool member = (groups & (1u << group)) != 0u;

                if(group % 2u != 0u)
                {
                    ImGui::SameLine();
                }

                if(ImGui::Checkbox(MaterialDecalGroup::Names[group], &member))
                {
                    groups = static_cast<std::uint8_t>(member ? groups | (1u << group) : groups & ~(1u << group));
                    material.decalGroups = groups;
                }
            }

            ImGui::EndGroup();
            ImGui::EndDisabled();
        }

        if(rows.Begin("Porosity"))
        {
            bool automaticPorosity = !material.porosity.has_value();

            if(ImGui::Checkbox("Auto##Porosity", &automaticPorosity))
            {
                material.porosity = automaticPorosity ? std::optional<float>{} :
                    std::optional<float>{MaterialAutomaticPorosity(material.metallic)};
            }

            ImGui::SameLine();
            float porosity = material.porosity ? *material.porosity : MaterialAutomaticPorosity(material.metallic);
            ImGui::BeginDisabled(automaticPorosity);
            ImGui::SetNextItemWidth(rows.ValueWidth());

            if(SliderInput::SliderFloat("##Porosity value", &porosity, 0.0f, 1.0f, "%.2f"))
            {
                material.porosity = porosity;
            }

            ImGui::EndDisabled();
            ImGui::SetItemTooltip("How much the surface darkens when wet (concrete about 0.8, wood 0.6, plastic 0.1, metal "
                "0). Automatic: 0.5 for dielectrics, falling to 0 with metalness.");
        }

        if(rows.Begin("Accepts accumulation"))
        {
            bool accepts = material.acceptsAccumulation ? *material.acceptsAccumulation :
                (material.decalGroups ? *material.decalGroups : automaticGroups) != MaterialDecalGroup::Foliage;

            if(ImGui::Checkbox("##Accepts accumulation", &accepts))
            {
                material.acceptsAccumulation = accepts;
            }

            ImGui::SetItemTooltip("Whether grime, soot, dust and wetness may collect on the surface (on unless the material "
                "is only Foliage).");

            if(rows.Reset(material.acceptsAccumulation.has_value()))
            {
                material.acceptsAccumulation.reset();
            }
        }

        rows.EndSection();
    }


    if(rows.Begin("Solid for air"))
    {
        ImGui::BeginDisabled(material.opacityMode != MaterialOpacityMode::Masked);
        ImGui::Checkbox("##Solid for air", &material.airSolid);
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Masked surfaces let AIR wind and mist through. Set this for surfaces that should block them "
            "(dense hedges, solid-looking panels). Applies to Masked materials only.");

        if(rows.Reset(Differs(material.airSolid, Defaults.airSolid)))
        {
            material.airSolid = Defaults.airSolid;
        }
    }
}

std::optional<std::string>* MaterialDetailsPanel::GetTextureSlot(TextureSlot slot)
{
    if(!m_material)
    {
        return nullptr;
    }

    switch(slot)
    {
    case TextureSlot::BaseColor:
        return &m_material->baseColorTexture;
    case TextureSlot::Normal:
        return &m_material->normalTexture;
    case TextureSlot::Roughness:
        return &m_material->roughnessTexture;
    case TextureSlot::Metallic:
        return &m_material->metallicTexture;
    case TextureSlot::ARM:
        return &m_material->armTexture;
    case TextureSlot::AO:
        return &m_material->aoTexture;
    case TextureSlot::Height:
        return &m_material->heightTexture;
    case TextureSlot::Opacity:
        return &m_material->opacityTexture;
    case TextureSlot::Emission:
        return &m_material->emissionTexture;
    case TextureSlot::Subsurface:
        return &m_material->subsurfaceTexture;
    case TextureSlot::Layers:
        return &m_material->layersTexture;
    case TextureSlot::Specular:
        return &m_material->specularTexture;
    case TextureSlot::Anisotropy:
        return &m_material->anisotropyTexture;
    }

    return nullptr;
}

bool MaterialDetailsPanel::DrawTextureTileImage(const AssetRecord& texture, ImVec2 minimum, ImVec2 maximum, bool pickerTile,
    std::string* error)
{
    if(!m_services.thumbnails || !m_drawPaths || !m_drawRegistry)
    {
        return false;
    }

    auto& cache = m_services.thumbnails->GetTextureThumbnailCache();
    auto& requests = pickerTile ? m_texturePickerRequests : m_inlineTileRequests;
    const auto identity = texture.id.ToReference();
    const auto ticket = cache.Request(*m_drawPaths, *m_drawRegistry, texture, TextureThumbnailCache::Consumer::MaterialInspector);
    auto& request = requests[identity];

    if(request.ticket && request.ticket != ticket)
    {
        cache.Release(request.ticket, TextureThumbnailCache::Consumer::MaterialInspector);
    }

    request.ticket = ticket;
    request.visible = true;
    const auto* image = cache.Query(ticket);

    if(image && !image->invalidated && image->error.empty() && image->texture.GetResource())
    {
        const float extent = (std::min)(maximum.x - minimum.x, maximum.y - minimum.y);
        const float scale = extent / static_cast<float>((std::max)(image->width, image->height));
        const ImVec2 size(image->width * scale, image->height * scale);
        const ImVec2 position(minimum.x + (maximum.x - minimum.x - size.x) * 0.5f,
            minimum.y + (maximum.y - minimum.y - size.y) * 0.5f);
        ImGui::GetWindowDrawList()->AddImage(static_cast<ImTextureID>(cache.GetHandle(*image).ptr), position,
            ImVec2(position.x + size.x, position.y + size.y));
        return true;
    }

    if(error && image)
    {
        *error = image->error;
    }

    return false;
}

void MaterialDetailsPanel::DrawTextureSlot(TextureSlot slot, std::optional<std::string>& reference, float nameWidth)
{
    ImGui::PushID(static_cast<int>(slot));
    const float size = ImGui::GetFrameHeight();
    const bool selectionValid = TextureSelectionValid();
    const AssetRecord* record = nullptr;
    std::string display;
    std::string description;
    bool missing = false;

    if(reference && m_drawRegistry)
    {
        const auto id = AssetID::ParseReference(*reference);
        record = id ? m_drawRegistry->Find(*id) : nullptr;
        missing = true;

        if(record && record->type == AssetType::Texture)
        {
            display = record->relativePath.stem().string();
            description = record->relativePath.generic_string();
            const auto availability = ResolveAvailability(record->id);
            missing = availability != AssetAvailability::Available;
            description += "\n";
            description += TextureAvailabilityReason(*record, availability);
        }
        else
        {
            display = id ? "Missing texture" : "Invalid reference";
            description = !id ? "Invalid texture reference." : record ? "Registry type mismatch: expected Texture." :
                "Asset is not registered.";
            record = nullptr;
        }
    }

    ImGui::BeginDisabled(!selectionValid);
    const bool clicked = ImGui::InvisibleButton("##TextureTile", ImVec2(size, size));
    ImGui::EndDisabled();
    const ImVec2 minimum = ImGui::GetItemRectMin();
    const ImVec2 maximum = ImGui::GetItemRectMax();
    const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
    ImDrawList& draw = *ImGui::GetWindowDrawList();

    if(reference)
    {
        draw.AddRectFilled(minimum, maximum, IM_COL32(55, 55, 55, 255));

        if(record && !missing)
        {
            DrawTextureTileImage(*record, ImVec2(minimum.x + 1.0f, minimum.y + 1.0f),
                ImVec2(maximum.x - 1.0f, maximum.y - 1.0f), false);
        }

        draw.AddRect(minimum, maximum, missing ? IM_COL32(255, 166, 77, 255) : IM_COL32(66, 150, 250, 255));
    }
    else
    {
        DrawDashedRectangle(draw, minimum, maximum, hovered ? IM_COL32(150, 155, 162, 255) : IM_COL32(85, 90, 98, 255));
    }

    if(hovered)
    {
        ImGui::SetTooltip("%s%s", reference ? description.c_str() : "No texture.",
            selectionValid ? "\nClick to choose; right-click to clear." :
            "\nThe material changed on disk or its project is not the open one: reopen it to choose a texture.");
    }

    if(selectionValid && reference && ImGui::BeginPopupContextItem("TextureSlotMenu"))
    {
        if(ImGui::MenuItem("Clear"))
        {
            reference.reset();
        }

        ImGui::EndPopup();
    }

    // The filename beside the box opens the picker too (stage 1 fix: people click the name, not only the small box).
    bool labelClicked = false;

    if(!display.empty() && nameWidth > 24.0f)
    {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        const std::string label = FilenameLabel(display, nameWidth);

        if(missing)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.3f, 1.0f), "%s", label.c_str());
        }
        else
        {
            ImGui::TextDisabled("%s", label.c_str());
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s%s", description.c_str(), selectionValid ? "\nClick to choose another texture." : "");
        }

        labelClicked = selectionValid && ImGui::IsItemClicked(ImGuiMouseButton_Left);
    }

    if(clicked || labelClicked)
    {
        DismissTexturePicker();
        m_texturePicker = TexturePickerIdentity{*m_record, m_projectRoot, slot, m_texturePickerGeneration};
        m_textureSearch.fill(0);
        m_refreshTextureChoices = true;
        ImGui::OpenPopup("TexturePicker");
    }

    DrawTexturePicker(slot);
    ImGui::PopID();
}

void MaterialDetailsPanel::DrawTexturePicker(TextureSlot slot)
{
    ImGui::SetNextWindowSize(ImVec2(360.0f, 480.0f), ImGuiCond_Appearing);

    if(ImGui::BeginPopup("TexturePicker"))
    {
        m_texturePickerDrawn = true;

        if(!TextureSelectionValid() || !TexturePickerMatches(slot) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        {
            ImGui::CloseCurrentPopup();
            DismissTexturePicker();
        }
        else
        {
            DrawTexturePickerContents(slot);
        }

        ImGui::EndPopup();
    }

    if(m_texturePicker && m_texturePicker->slot == slot && !ImGui::IsPopupOpen("TexturePicker"))
    {
        DismissTexturePicker();
    }
}

void MaterialDetailsPanel::DismissTexturePicker()
{
    m_texturePickerFolder.clear();
    PruneTextureThumbnailRequests(m_texturePickerRequests, true);
    m_texturePicker.reset();
    m_texturePickerError.clear();

    // Opening the picker always starts from a fresh scan.
    m_texturePickerListing.reset();
}

void MaterialDetailsPanel::PruneTextureThumbnailRequests(std::map<std::string, TextureThumbnailRequest>& requests, bool all)
{
    for(auto request = requests.begin(); request != requests.end();)
    {
        if(!all && request->second.visible)
        {
            ++request;
            continue;
        }

        if(m_services.thumbnails && request->second.ticket)
        {
            m_services.thumbnails->GetTextureThumbnailCache().Release(request->second.ticket,
                TextureThumbnailCache::Consumer::MaterialInspector);
        }

        request = requests.erase(request);
    }
}

bool MaterialDetailsPanel::TexturePickerMatches(TextureSlot slot) const
{
    if(!m_texturePicker || !m_record || !m_material || !m_drawPaths || !m_drawRegistry ||
        m_texturePicker->slot != slot || m_texturePicker->generation != m_texturePickerGeneration ||
        m_texturePicker->project != m_drawPaths->GetRoot() || m_projectRoot != m_drawPaths->GetRoot())
    {
        return false;
    }

    const auto& opened = m_texturePicker->material;
    const auto* current = m_drawRegistry->Find(opened.id);
    return m_record->id == opened.id && m_record->relativePath == opened.relativePath &&
        current && current->type == AssetType::Material && current->relativePath == opened.relativePath;
}

bool MaterialDetailsPanel::ApplyTextureSelection(const AssetRecord* texture)
{
    if(!m_texturePicker || !TexturePickerMatches(m_texturePicker->slot) ||
        ProjectAssetResolver::Resolve(*m_drawPaths, *m_drawRegistry, m_texturePicker->material.id).status !=
            AssetAvailability::Available)
    {
        m_texturePickerError = "Material changed or is unavailable. Reopen the texture picker.";
        m_status = m_texturePickerError;
        return false;
    }

    auto* reference = GetTextureSlot(m_texturePicker->slot);

    if(!reference)
    {
        m_texturePickerError = "The active texture slot is no longer available.";
        m_status = m_texturePickerError;
        return false;
    }

    if(texture)
    {
        const auto* current = m_drawRegistry->Find(texture->id);

        if(!current || current->type != AssetType::Texture || current->relativePath != texture->relativePath ||
            ProjectAssetResolver::Resolve(*m_drawPaths, *m_drawRegistry, texture->id).status != AssetAvailability::Available)
        {
            m_texturePickerError = "The selected texture is no longer available. Refresh textures and retry.";
            m_status = m_texturePickerError;
            m_refreshTextureChoices = true;
            return false;
        }

        *reference = current->id.ToReference();
    }
    else
    {
        reference->reset();
    }

    // Draw's change detection schedules validation and the 400 ms autosave.
    ImGui::CloseCurrentPopup();
    DismissTexturePicker();
    return true;
}

void MaterialDetailsPanel::RefreshTextureChoices()
{
    const auto textures = m_drawRegistry->GetAssets(AssetType::Texture);
    const bool registryMatches = textures.size() == m_texturePickerRegistry.size() &&
        std::equal(textures.begin(), textures.end(), m_texturePickerRegistry.begin(),
            [](const AssetRecord& left, const AssetRecord& right)
            {
                return left.id == right.id && left.type == right.type && left.relativePath == right.relativePath;
            });

    if(!m_refreshTextureChoices && registryMatches)
    {
        return;
    }

    PruneTextureThumbnailRequests(m_texturePickerRequests, true);
    m_textureChoices = textures;
    std::sort(m_textureChoices.begin(), m_textureChoices.end(),
        [](const AssetRecord& left, const AssetRecord& right)
        {
            return left.relativePath < right.relativePath;
        });
    m_texturePickerRegistry = textures;
    m_refreshTextureChoices = false;
    ++m_textureChoicesGeneration;
}

AssetAvailability MaterialDetailsPanel::ResolveAvailability(const AssetID& id)
{
    if(m_services.availability)
    {
        return m_services.availability->Find(*m_drawPaths, *m_drawRegistry, id);
    }

    return ProjectAssetResolver::Resolve(*m_drawPaths, *m_drawRegistry, id).status;
}

bool MaterialDetailsPanel::DrawTextureTile(const AssetRecord& texture, float extent, bool selected)
{
    const auto identity = texture.id.ToReference();
    const auto filename = texture.relativePath.filename().string();
    ImGui::PushID(identity.c_str());
    const auto start = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##TextureTile", ImVec2(extent, extent));
    const bool hovered = ImGui::IsItemHovered();
    std::string error;

    if(ImGui::IsItemVisible())
    {
        const ImVec2 end(start.x + extent, start.y + extent);
        auto* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(start, end, IM_COL32(55, 55, 55, 255));

        if(!DrawTextureTileImage(texture, ImVec2(start.x + 3.0f, start.y + 3.0f), ImVec2(end.x - 3.0f, end.y - 3.0f), true,
            &error))
        {
            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(start.x + 6.0f, start.y + 6.0f),
                IM_COL32(190, 190, 190, 255), "Pending / unavailable", nullptr, extent - 12.0f);
        }

        if(selected || hovered)
        {
            draw->AddRect(start, end, selected ? IM_COL32(110, 175, 255, 255) : IM_COL32(150, 150, 150, 255),
                0.0f, 0, selected ? 2.0f : 1.0f);
        }
    }

    const auto label = FilenameLabel(filename, extent);
    ImGui::TextUnformatted(label.c_str());

    if(hovered || ImGui::IsItemHovered())
    {
        const auto path = texture.relativePath.generic_string();
        ImGui::SetTooltip("%s%s%s", path.c_str(), error.empty() ? "" : "\n", error.c_str());
    }

    ImGui::PopID();
    return pressed;
}

const MaterialDetailsPanel::TexturePickerListing& MaterialDetailsPanel::GetTexturePickerListing()
{
    const ProjectPaths& paths = *m_drawPaths;
    const auto now = std::chrono::steady_clock::now();
    const bool current = m_texturePickerListing &&
        m_texturePickerListing->texturesDirectory.native() == paths.GetTexturesDirectory().native() &&
        m_texturePickerListing->folder.native() == m_texturePickerFolder.native() &&
        m_texturePickerListing->choicesGeneration == m_textureChoicesGeneration &&
        now - m_texturePickerListing->scannedAt < TexturePickerRescanInterval;

    if(current)
    {
        return *m_texturePickerListing;
    }

    TexturePickerListing listing;
    listing.texturesDirectory = paths.GetTexturesDirectory();
    listing.choicesGeneration = m_textureChoicesGeneration;
    listing.scannedAt = now;

    // Only enumerate the current directory; canonical checks also exclude escaping junctions.
    std::error_code error;
    const auto root = std::filesystem::canonical(paths.GetTexturesDirectory(), error);

    if(error)
    {
        listing.folder = m_texturePickerFolder;
        m_texturePickerListing = std::move(listing);
        return *m_texturePickerListing;
    }

    listing.texturesAvailable = true;
    auto folder = root / m_texturePickerFolder;
    const auto resolvedFolder = std::filesystem::canonical(folder, error);

    if(error || !IsPathWithin(resolvedFolder, root))
    {
        m_texturePickerFolder.clear();
        folder = root;
    }

    listing.folder = m_texturePickerFolder;
    std::filesystem::directory_iterator entry(folder, error), end;

    for(; !error && entry != end; entry.increment(error))
    {
        std::error_code childError;
        const auto resolved = std::filesystem::canonical(entry->path(), childError);

        if(childError || !IsPathWithin(resolved, root))
        {
            continue;
        }

        if(entry->is_directory(childError) && !childError)
        {
            listing.folders.push_back(entry->path().filename());
        }
    }

    listing.readError = static_cast<bool>(error);
    std::sort(listing.folders.begin(), listing.folders.end());
    const auto shownFolder = (paths.GetTexturesDirectory() / m_texturePickerFolder).lexically_normal();

    for(std::size_t index = 0; index < m_textureChoices.size(); ++index)
    {
        const auto& texture = m_textureChoices[index];

        if(!ProjectAssetRegistry::PathsEqual((paths.GetRoot() / texture.relativePath).lexically_normal().parent_path(),
            shownFolder))
        {
            continue;
        }

        std::error_code textureError;
        const auto resolved = std::filesystem::canonical(paths.GetRoot() / texture.relativePath, textureError);

        if(!textureError && IsPathWithin(resolved, root))
        {
            listing.textures.push_back(index);
        }
    }

    m_texturePickerListing = std::move(listing);
    return *m_texturePickerListing;
}

void MaterialDetailsPanel::DrawTextureGrid(TextureSlot slot)
{
    // The scan is drawn as it was taken; the Textures root and the folder's checks run again on every rescan.
    const TexturePickerListing& listing = GetTexturePickerListing();

    if(!listing.texturesAvailable)
    {
        ImGui::TextDisabled("Textures folder is unavailable.");
        return;
    }

    ImGui::TextUnformatted((std::filesystem::path("Textures") / m_texturePickerFolder).generic_string().c_str());

    if(!m_texturePickerFolder.empty() && ImGui::SmallButton("Up to parent folder"))
    {
        m_texturePickerFolder = m_texturePickerFolder.parent_path();
        return;
    }

    for(const auto& child : listing.folders)
    {
        const auto position = ImGui::GetCursorScreenPos();
        const float iconSize = ImGui::GetFontSize();
        const float spacing = iconSize + ImGui::GetStyle().ItemInnerSpacing.x;
        const auto label = m_services.icons ? "##Folder" + child.string() : "[Folder] " + child.string();

        if(ImGui::Selectable(label.c_str(), false, ImGuiSelectableFlags_DontClosePopups))
        {
            m_texturePickerFolder /= child;
            return;
        }

        if(m_services.icons)
        {
            auto* draw = ImGui::GetWindowDrawList();
            m_services.icons->Draw(*draw, EditorIcon::Folder, position, ImVec2(iconSize, iconSize),
                ImGui::GetColorU32(ImGuiCol_Text));
            draw->AddText(ImVec2(position.x + spacing, position.y),
                ImGui::GetColorU32(ImGuiCol_Text), child.string().c_str());
        }
    }

    if(listing.readError)
    {
        ImGui::TextDisabled("Unable to read this folder.");
    }

    const auto* reference = GetTextureSlot(slot);

    if(!reference || !ImGui::BeginTable("TextureGrid", 2, ImGuiTableFlags_SizingStretchSame))
    {
        return;
    }

    const std::string search = Lowercase(m_textureSearch.data());
    size_t matches = 0;

    // A chosen texture dismisses the picker, which discards the listing; the loop ends right after it.
    for(const std::size_t index : listing.textures)
    {
        const auto& texture = m_textureChoices[index];

        if(Lowercase(texture.relativePath.filename().string()).find(search) == std::string::npos)
        {
            continue;
        }

        ++matches;
        ImGui::TableNextColumn();
        const float extent = (std::max)(32.0f, (std::min)(120.0f, ImGui::GetContentRegionAvail().x));
        const bool selected = *reference && **reference == texture.id.ToReference();

        if(DrawTextureTile(texture, extent, selected) && ApplyTextureSelection(&texture))
        {
            break;
        }
    }

    ImGui::EndTable();

    if(matches == 0)
    {
        ImGui::TextDisabled("No matching registered textures.");
    }
}

void MaterialDetailsPanel::DrawTexturePickerContents(TextureSlot slot)
{
    ImGui::TextUnformatted("Select texture");
    ImGui::SameLine();

    if(ImGui::Button("Close"))
    {
        ImGui::CloseCurrentPopup();
        DismissTexturePicker();
        return;
    }

    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##Search", "Search filenames...", m_textureSearch.data(), m_textureSearch.size());

    if(ImGui::SmallButton("Refresh textures"))
    {
        if(m_services.thumbnails)
        {
            auto& cache = m_services.thumbnails->GetTextureThumbnailCache();

            for(const auto& texture : m_drawRegistry->GetAssets(AssetType::Texture))
            {
                cache.Invalidate((m_drawPaths->GetRoot() / texture.relativePath).lexically_normal());
            }
        }

        ++m_previewTextureRefresh;
        m_refreshTextureChoices = true;
        m_texturePickerError.clear();
    }

    ImGui::SameLine();
    const auto* reference = GetTextureSlot(slot);

    if(ImGui::Selectable("None", reference && !*reference, ImGuiSelectableFlags_DontClosePopups, ImVec2(80.0f, 0.0f)) &&
        ApplyTextureSelection(nullptr))
    {
        return;
    }

    if(!m_texturePickerError.empty())
    {
        ImGui::TextWrapped("%s", m_texturePickerError.c_str());
    }

    RefreshTextureChoices();

    for(auto& [identity, request] : m_texturePickerRequests)
    {
        request.visible = false;
    }

    ImGui::Separator();

    if(ImGui::BeginChild("TextureList", ImVec2(0.0f, 0.0f)))
    {
        DrawTextureGrid(slot);
    }

    ImGui::EndChild();
    PruneTextureThumbnailRequests(m_texturePickerRequests, false);
}

MaterialDetailsPanel::HeightPrecision MaterialDetailsPanel::QueryHeightPrecision(const std::string& reference)
{
    if(m_heightPrecision.reference == reference && m_heightPrecision.generation == m_heightPrecisionGeneration)
    {
        return m_heightPrecision;
    }

    HeightPrecision precision;
    precision.reference = reference;
    precision.generation = m_heightPrecisionGeneration;
    const auto id = AssetID::ParseReference(reference);
    const auto resolved = id && m_drawPaths && m_drawRegistry ?
        ProjectAssetResolver::Resolve(*m_drawPaths, *m_drawRegistry, *id) : AssetResolution{};

    if(resolved.status == AssetAvailability::Available && TextureImport::IsCompressibleSource(resolved.resolvedPath))
    {
        TextureImportSettings settings;
        precision.known = TextureImport::Load(resolved.resolvedPath, settings);
        precision.path = resolved.resolvedPath;
        precision.sixteenBit = settings.compressionAssigned && settings.compression == TextureCompression::R16;
        // 16-bit PNG and 16-bit uncompressed DDS (Substance Designer's R16 exports) alike.
        ImageInfo info;
        precision.sixteenBitSource = ImageLoader::Info(resolved.resolvedPath, info) && info.sixteenBit;
    }

    m_heightPrecision = precision;
    return precision;
}

void MaterialDetailsPanel::InvalidateHeightPrecision()
{
    ++m_heightPrecisionGeneration;
}

std::optional<std::filesystem::path> MaterialDetailsPanel::TakeSixteenBitHeightRequest()
{
    return std::exchange(m_sixteenBitHeightRequest, std::nullopt);
}

bool MaterialDetailsPanel::HasUnsavedChanges() const
{
    return m_material && m_savedMaterial && !EqualMaterials(*m_material, *m_savedMaterial);
}

bool MaterialDetailsPanel::TakeRefreshRequest()
{
    return std::exchange(m_refreshRequested, false);
}

bool MaterialDetailsPanel::TakeLocateRequest()
{
    return std::exchange(m_locateRequested, false);
}

void MaterialDetailsPanel::Revert()
{
    DismissTexturePicker();
    ++m_texturePickerGeneration;

    m_material = m_savedMaterial;
    m_status.clear();
    m_externalConflict = false;
    m_showConflictConfirmation = false;
    m_saveScheduled = false;
    m_persistenceState = PersistenceState::Saved;
}

std::optional<std::filesystem::path> MaterialDetailsPanel::TakeSavedMaterialSource()
{
    return std::exchange(m_savedThumbnailSource, std::nullopt);
}

bool MaterialDetailsPanel::Save(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool overwriteConflict)
{
    m_saveScheduled = false;

    if(!HasUnsavedChanges() && !m_externalConflict)
    {
        m_persistenceState = PersistenceState::Saved;
        return true;
    }

    m_persistenceState = PersistenceState::Saving;
    const bool saved = WriteMaterial(paths, registry, overwriteConflict);
    m_persistenceState = saved ? PersistenceState::Saved : PersistenceState::Failed;
    return saved;
}

bool MaterialDetailsPanel::WriteMaterial(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    bool overwriteConflict)
{
    if(!m_record || !m_material || paths.GetRoot() != m_projectRoot)
    {
        m_status = "No loaded material in the current project.";
        return false;
    }

    const auto* record = registry.Find(m_record->id);

    if(!record || record->type != AssetType::Material || record->relativePath != m_record->relativePath)
    {
        m_status = "Material registry identity or path changed. Save rejected.";
        return false;
    }

    const auto resolved = ProjectAssetResolver::Resolve(paths, registry, record->id);
    std::string current;

    if(resolved.status != AssetAvailability::Available || !ReadMaterialBytes(resolved.resolvedPath, current))
    {
        m_status = "Material is missing, inaccessible, or has an invalid project path. Save rejected.";
        return false;
    }

    const auto& expected = overwriteConflict ? m_conflictBytes : m_savedBytes;

    if(current != expected || (m_externalConflict && !overwriteConflict))
    {
        m_conflictBytes = std::move(current);
        m_externalConflict = true;
        m_showConflictConfirmation = true;
        m_status = "External file changes detected. Choose explicitly whether to overwrite, or cancel and Refresh.";
        return false;
    }

    try
    {
        // Precompute the exact serializer output before replacement; no fallible reread after publishing.
        std::string saved = MaterialAssetSerializer::Serialize(*m_material).dump(4) + '\n';
        MaterialAssetData baseline = *m_material;
        auto thumbnailSource = resolved.resolvedPath;
        MaterialSavedRevision revision{std::filesystem::canonical(paths.GetRoot()), record->id,
            record->relativePath, saved, m_saveSequence + 1};
        // Allocate notification storage before publishing the file replacement.
        m_savedMaterialRevisions.reserve(m_savedMaterialRevisions.size() + 1);

        if(!MaterialAssetSerializer::SaveToFile(*m_material, resolved.resolvedPath, &m_status))
        {
            return false;
        }

        ++m_saveSequence;
        CoalesceMaterialSavedRevision(m_savedMaterialRevisions, std::move(revision));
        m_savedThumbnailSource = std::move(thumbnailSource);
        m_savedMaterial = std::move(baseline);
        m_savedBytes = std::move(saved);
        m_externalConflict = false;

        m_showConflictConfirmation = false;
        m_status.clear();
        return true;
    }
    catch(const std::exception& error)
    {
        m_status = error.what();
        return false;
    }
}

void MaterialDetailsPanel::DrawConflictPopup(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    bool protectedAction)
{
    // One modal per session: the session's address keeps two sessions' popups apart.
    ImGui::PushID(this);

    if(m_showConflictConfirmation && !protectedAction && !ImGui::IsPopupOpen("External material changes"))
    {
        ImGui::OpenPopup("External material changes");
    }

    bool conflictOpen = true;

    if(ImGui::BeginPopupModal("External material changes", &conflictOpen, ImGuiWindowFlags_AlwaysAutoResize))
    {
        if(m_record)
        {
            ImGui::TextUnformatted(m_record->relativePath.generic_string().c_str());
        }

        ImGui::TextWrapped("%s", m_status.c_str());

        if(ImGui::Button("Overwrite external changes") && Save(paths, registry, true))
        {
            ImGui::CloseCurrentPopup();
        }

        ImGui::SameLine();

        if(ImGui::Button("Cancel"))
        {
            m_showConflictConfirmation = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    if(!conflictOpen)
    {
        m_showConflictConfirmation = false;
    }

    ImGui::PopID();
}

MaterialDetailsPanel::LeaveDecision MaterialDetailsPanel::DrawUnsavedConfirmation(const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    if(!HasUnsavedChanges())
    {
        m_leaveFlushAttempted = false;
        return LeaveDecision::Proceed;
    }

    if(!m_leaveFlushAttempted)
    {
        m_leaveFlushAttempted = true;

        if(!m_externalConflict && Save(paths, registry))
        {
            m_leaveFlushAttempted = false;
            return LeaveDecision::Proceed;
        }
    }

    constexpr const char* title = "Unsaved material changes";

    if(!ImGui::IsPopupOpen(title))
    {
        ImGui::OpenPopup(title);
    }

    LeaveDecision decision = LeaveDecision::Pending;
    bool confirmationOpen = true;

    if(ImGui::BeginPopupModal(title, &confirmationOpen, ImGuiWindowFlags_AlwaysAutoResize))
    {
        if(m_record)
        {
            ImGui::TextUnformatted(m_record->relativePath.generic_string().c_str());
        }

        ImGui::TextUnformatted("Material changes could not be saved. Retry, discard, or cancel?");
        ImGui::TextWrapped("%s", m_status.c_str());

        if(ImGui::Button("Retry") && Save(paths, registry))
        {
            decision = LeaveDecision::Proceed;
        }

        ImGui::SameLine();

        if(ImGui::Button("Discard"))
        {
            Revert();
            decision = LeaveDecision::Proceed;
        }

        ImGui::SameLine();

        if(ImGui::Button("Cancel"))
        {
            m_showConflictConfirmation = false;
            decision = LeaveDecision::Cancel;
        }

        if(m_externalConflict)
        {
            ImGui::TextWrapped("The file changed outside Engine. Overwrite replaces those external changes.");

            if(ImGui::Button("Overwrite external changes") && Save(paths, registry, true))
            {
                decision = LeaveDecision::Proceed;
            }
        }

        if(decision != LeaveDecision::Pending)
        {
            m_leaveFlushAttempted = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    if(!confirmationOpen)
    {
        m_showConflictConfirmation = false;
        m_leaveFlushAttempted = false;
        decision = LeaveDecision::Cancel;
    }

    return decision;
}

std::vector<MaterialSavedRevision> MaterialDetailsPanel::TakeSavedMaterialRevisions()
{
    return std::exchange(m_savedMaterialRevisions, {});
}

void MaterialDetailsPanel::EndWorkingMaterial()
{
    if(m_workingWasActive && m_record)
    {
        std::error_code error;
        const auto root = std::filesystem::canonical(m_projectRoot, error);

        if(!error)
        {
            m_workingMaterialRevisions.push_back({root, m_record->id, m_record->relativePath,
                ++m_workingSequence, m_saveSequence, MaterialWorkingRevision::Action::Leave, std::nullopt});
        }
    }

    m_workingWasActive = false;
}

void MaterialDetailsPanel::ResetWorkingMaterialNotifications()
{
    m_workingMaterialRevisions.clear();
    m_lastWorkingDraft.reset();
    m_lastWorkingBaseline.reset();
    m_workingWasActive = false;
}

std::vector<MaterialWorkingRevision> MaterialDetailsPanel::TakeWorkingMaterialRevisions(bool active)
{
    if(!active || !m_material || !m_record || !m_savedMaterial)
    {
        EndWorkingMaterial();
        m_lastWorkingDraft.reset();
        m_lastWorkingBaseline.reset();
        return std::exchange(m_workingMaterialRevisions, {});
    }

    if(m_workingWasActive && m_lastWorkingDraft && m_lastWorkingBaseline &&
       EqualMaterials(*m_lastWorkingDraft, *m_material) && EqualMaterials(*m_lastWorkingBaseline, *m_savedMaterial) &&
       m_lastWorkingSaveSequence == m_saveSequence)
    {
        return std::exchange(m_workingMaterialRevisions, {});
    }

    std::error_code error;
    const auto root = std::filesystem::canonical(m_projectRoot, error);

    if(error)
    {
        return std::exchange(m_workingMaterialRevisions, {});
    }

    MaterialWorkingRevision revision{root, m_record->id, m_record->relativePath, ++m_workingSequence, m_saveSequence};

    try
    {
        MaterialAssetSerializer::Serialize(*m_material); // Validate the entire draft before extracting parameters.
        const auto parametersOnly = [](MaterialAssetData data)
        {
            data.baseColorTexture.reset();
            data.normalTexture.reset();
            data.roughnessTexture.reset();
            data.metallicTexture.reset();
            data.armTexture.reset();
            data.aoTexture.reset();
            data.heightTexture.reset();
            data.opacityTexture.reset();
            data.emissionTexture.reset();
            data.subsurfaceTexture.reset();
            data.layersTexture.reset();
            data.specularTexture.reset();
            data.anisotropyTexture.reset();
            return data;
        };
        revision.parameters = parametersOnly(*m_material);

        if(m_lastWorkingDraft && m_lastWorkingSaveSequence != m_saveSequence &&
           EqualMaterials(*m_material, *m_savedMaterial))
        {
            revision.action = MaterialWorkingRevision::Action::Saved;
        }
        else
        {
            revision.action = EqualMaterials(*revision.parameters, parametersOnly(*m_savedMaterial)) ?
                MaterialWorkingRevision::Action::Restore : MaterialWorkingRevision::Action::Draft;
        }
    }
    catch(const std::exception&)
    {
        revision.action = MaterialWorkingRevision::Action::Invalid;
        revision.parameters.reset();
    }

    m_workingMaterialRevisions.push_back(std::move(revision));
    m_lastWorkingDraft = m_material;
    m_lastWorkingBaseline = m_savedMaterial;
    m_lastWorkingSaveSequence = m_saveSequence;
    m_workingWasActive = true;
    return std::exchange(m_workingMaterialRevisions, {});
}

const std::optional<MaterialPreviewRequest>& MaterialDetailsPanel::GetPreviewRequest()
{
    if(!m_material || !m_record)
    {
        m_previewRequest.reset();
        m_previewDraft.reset();
        return m_previewRequest;
    }

    const std::string identity = m_record->id.ToReference();

    if(m_previewDraft && m_previewIdentity == identity && m_previewProject == m_projectRoot &&
       EqualMaterials(*m_previewDraft, *m_material))
    {
        if(m_previewRequest)
        {
            m_previewRequest->dependencyRevision = m_previewTextureRefresh;
        }

        return m_previewRequest;
    }

    m_previewDraft = m_material;
    m_previewIdentity = identity;
    m_previewProject = m_projectRoot;
    m_previewRequest.reset();

    // Validate the draft through the established serializer without writing it.
    // Invalid edits remain editable/autosave-controlled, but are not sent to the GPU.
    try
    {
        MaterialAssetSerializer::Serialize(*m_material);
        Material material;
        MaterialParameterPropagation::Apply(material, *m_material);

        m_previewRequest = MaterialPreviewRequest{m_projectRoot, identity, ++m_previewRevision, material.GetGPUData()};
        m_previewRequest->textures = {m_material->baseColorTexture, m_material->normalTexture,
            m_material->roughnessTexture, m_material->metallicTexture, m_material->armTexture,
            m_material->aoTexture, m_material->heightTexture, MaterialOpacityTexture(*m_material),
            m_material->emissionTexture, m_material->subsurfaceTexture};
        m_previewRequest->dependencyRevision = m_previewTextureRefresh;
    }
    catch(const std::exception&)
    {
        // Safe idle state until a valid working copy is available again.
    }

    return m_previewRequest;
}

MaterialDetailsPanel::Summary MaterialDetailsPanel::Summarize() const
{
    Summary summary;

    if(!m_material)
    {
        return summary;
    }

    const MaterialAssetData& material = *m_material;
    std::vector<std::string> features{"Base", "Specular"};

    if(material.normalTexture)
    {
        features.push_back("Normal");
    }

    if(material.surfaceDetailMode == SurfaceDetailMode::ParallaxOcclusion)
    {
        features.push_back("POM");
    }
    else if(material.surfaceDetailMode == SurfaceDetailMode::GeometryWithParallaxFallback)
    {
        features.push_back("Displacement");
    }

    if(material.coatWeight > 0.0f)
    {
        features.push_back("Coat");
    }

    if(material.fuzzWeight > 0.0f)
    {
        features.push_back("Fuzz");
    }

    if(material.thinFilmWeight > 0.0f)
    {
        features.push_back("Thin film");
    }

    if(material.subsurfaceWeight > 0.0f)
    {
        features.push_back("Subsurface");
    }

    if(material.opacityMode != MaterialOpacityMode::Opaque)
    {
        constexpr const char* modes[] = {"Opaque", "Masked", "Blend", "Additive"};
        features.push_back(modes[(std::min)(static_cast<size_t>(material.opacityMode), std::size(modes) - 1)]);
    }

    if(material.transmissionWeight > 0.0f)
    {
        features.push_back("Transmission");
    }

    if(material.emissionLuminance > 0.0f)
    {
        features.push_back("Emission");
    }

    for(const auto& feature : features)
    {
        summary.features += summary.features.empty() ? feature : ", " + feature;
    }

    const std::optional<std::string>* textures[] = {&material.baseColorTexture, &material.normalTexture,
        &material.roughnessTexture, &material.metallicTexture, &material.armTexture, &material.aoTexture,
        &material.heightTexture, &material.opacityTexture, &material.emissionTexture, &material.subsurfaceTexture,
        &material.layersTexture, &material.specularTexture, &material.anisotropyTexture};

    for(const auto* texture : textures)
    {
        summary.textures += texture->has_value() ? 1u : 0u;
    }

    return summary;
}
