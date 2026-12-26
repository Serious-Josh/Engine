#include "MeshDetailsPanel.h"
#include "Editor/InspectorLayout.h"

#include "MaterialDetailsPanel.h"
#include "MeshImportUnitsEditor.h"
#include "UVTransformControls.h"
#include "Project/ProjectPaths.h"
#include "Renderer/Material.h"
#include "assets/ModelImporter.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectAssetResolver.h"

#include "imgui.h"

#include <algorithm>
#include <cstring>
#include <format>

namespace
{
    const char* ImportPolicyName(MeshImportUnitMode mode)
    {
        return mode == MeshImportUnitMode::Legacy ? "Legacy" : mode == MeshImportUnitMode::FileUnits ? "File Units" :
            "Manual Scale";
    }

    const char* LevelModeName(MeshLevelMode mode)
    {
        switch(mode)
        {
        case MeshLevelMode::Standard:
            return "Standard";
        case MeshLevelMode::Foliage:
            return "Foliage";
        case MeshLevelMode::Off:
            return "Off";
        default:
            return "Auto";
        }
    }

    const char* WindName(const MeshWindParameters& wind)
    {
        switch(wind.profile)
        {
        case MeshWindProfile::Auto:
            return "Auto (foliage detected on import)";
        case MeshWindProfile::None:
            return "Off";
        case MeshWindProfile::ClothRipple:
            return "Cloth ripple";
        case MeshWindProfile::Hanging:
            return "Hanging";
        case MeshWindProfile::Foliage:
            switch(wind.kind)
            {
            case MeshWindKind::Tree:
                return "Tree";
            case MeshWindKind::Conifer:
                return "Conifer";
            case MeshWindKind::Bush:
                return "Bush";
            case MeshWindKind::Grass:
                return "Grass";
            default:
                return "Custom foliage";
            }
        default:
            return "Other";
        }
    }

    // A label column and a value, as the material Details panel lays its rows out.
    void Row(const char* label, const std::string& value)
    {
        InspectorLayout::TextDisabled("%s", label);
        ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.38f);
        InspectorLayout::TextUnformatted(value.c_str());
    }
}

bool MeshDetailsPanel::Load(const AssetRecord& record, const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    std::string& error)
{
    if(record.type != AssetType::Mesh)
    {
        error = "The asset is not a mesh.";
        return false;
    }

    m_record = record;
    m_draft = record.meshImportUnits;
    m_manualScale = static_cast<float>(m_draft.scale);
    m_status.clear();
    m_previewRequest.reset();

    // The source's own unit scale, as the Import Units dialog showed it.
    try
    {
        const auto resolved = ProjectAssetResolver::Resolve(paths, registry, record.id);
        const double metres = ModelImporter::InspectFBXUnitScale(resolved.resolvedPath);
        m_sourceInfo = std::format("Effective FBX metres per source unit: {:.9g}", metres);
    }
    catch(const std::exception& exception)
    {
        m_sourceInfo = exception.what();
    }

    return true;
}

void MeshDetailsPanel::UpdateRecord(const AssetRecord& record)
{
    if(m_record && m_record->meshImportUnits != record.meshImportUnits && !HasPendingDraft())
    {
        // Applied (here or elsewhere): the draft follows the saved settings.
        m_draft = record.meshImportUnits;
        m_manualScale = static_cast<float>(m_draft.scale);
    }

    m_record = record;
}

MeshDetailsPanel::MeshDetailsPanel() = default;
MeshDetailsPanel::~MeshDetailsPanel() = default;

int MeshDetailsPanel::GetPreviewSlotIndex() const noexcept
{
    return m_slotMaterial && m_slotMaterial->IsLoaded() ? m_selectedSlotIndex : -1;
}

void MeshDetailsPanel::LoadSelectedSlotMaterial(const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    std::string reference;

    if(m_record && !m_selectedSlot.empty())
    {
        const auto current = std::find_if(m_record->defaultMaterials.begin(), m_record->defaultMaterials.end(),
            [&](const MeshDefaultMaterial& entry) { return entry.slot == m_selectedSlot; });

        if(current != m_record->defaultMaterials.end())
        {
            reference = current->material;
        }
    }

    if(reference == m_slotMaterialReference)
    {
        return;
    }

    m_slotMaterialReference = reference;
    m_slotMaterial.reset();
    const auto id = reference.empty() ? std::nullopt : AssetID::ParseReference(reference);
    const AssetRecord* record = id ? registry.Find(*id) : nullptr;

    if(record && record->type == AssetType::Material)
    {
        auto material = std::make_unique<MaterialDetailsPanel>();

        if(material->Load(*record, paths, registry))
        {
            m_slotMaterial = std::move(material);
        }
    }
}

const std::optional<MaterialPreviewRequest>& MeshDetailsPanel::GetPreviewRequest(const std::filesystem::path& projectRoot)
{
    if(!m_record)
    {
        m_previewRequest.reset();
        return m_previewRequest;
    }

    // P5-1: the selected slot's material (its textures included); the other submeshes draw neutral grey.
    if(GetPreviewSlotIndex() >= 0)
    {
        if(const std::optional<MaterialPreviewRequest>& slotRequest = m_slotMaterial->GetPreviewRequest())
        {
            m_previewRequest = *slotRequest;
            m_previewRequest->materialIdentity = "mesh:" + m_record->id.ToReference() + "|slot:" + m_selectedSlot + "|" +
                slotRequest->materialIdentity;

            // UV tiling per mesh (U2): the slot's default tiling (the fields' value, so a drag previews live) replaces the
            // material's own legacy transform, as it does on placed objects.
            const UVTransform* saved = SurfaceUV::FindSlot(m_record->defaultUVTransforms, m_selectedSlot);
            const std::optional<UVTransform> shown = m_uvDraftSlot == m_selectedSlot ? std::optional<UVTransform>(m_uvDraft) :
                saved ? std::optional<UVTransform>(*saved) : std::nullopt;

            if(shown && !shown->IsIdentity())
            {
                float* uv = m_previewRequest->material.uvTransform;
                uv[0] = shown->tiling[0];
                uv[1] = shown->tiling[1];
                uv[2] = shown->offset[0];
                uv[3] = shown->offset[1];
                m_previewRequest->material.opacityFlags |= GpuMaterialOpacityFlags::UvTransform;
                m_previewRequest->materialIdentity += "|uv:" + SurfaceUV::ToJsonText(*shown);
            }

            return m_previewRequest;
        }
    }

    const std::string identity = "mesh:" + m_record->id.ToReference();

    if(!m_previewRequest || m_previewRequest->materialIdentity != identity || m_previewRequest->projectRoot != projectRoot)
    {
        // The mesh thumbnails' neutral grey.
        Material neutral;
        std::fill(std::begin(neutral.baseColor), std::end(neutral.baseColor), 0.5f);
        MaterialPreviewRequest request;
        request.projectRoot = projectRoot;
        request.materialIdentity = identity;
        request.revision = 1;
        request.material = neutral.GetGPUData();
        m_previewRequest = std::move(request);
    }

    return m_previewRequest;
}

void MeshDetailsPanel::Draw(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool protectedAction,
    const MaterialPreviewRenderer::InteractiveMeshInfo* mesh)
{
    InspectorLayout::Scope inspectorRows;

    if(!m_record)
    {
        return;
    }

    // Header: name, type and path, then the last operation's result.
    InspectorLayout::TextUnformatted(m_record->relativePath.stem().string().c_str());
    ImGui::SameLine();
    InspectorLayout::TextDisabled("Mesh");
    InspectorLayout::TextDisabled("%s", m_record->relativePath.generic_string().c_str());

    if(!m_status.empty())
    {
        InspectorLayout::TextLine("%s", m_status.c_str());
    }

    ImGui::Separator();
    ImGui::BeginChild("##MeshDetails", ImVec2(0.0f, 0.0f), false);
    DrawInfo(mesh);
    DrawMaterialSlots(registry, protectedAction, mesh);
    LoadSelectedSlotMaterial(paths, registry);
    DrawImport(protectedAction);
    DrawLevels(mesh);
    DrawWind(mesh);
    ImGui::EndChild();
}

void MeshDetailsPanel::DrawInfo(const MaterialPreviewRenderer::InteractiveMeshInfo* mesh)
{
    if(!InspectorLayout::CollapsingHeader("Info", ImGuiTreeNodeFlags_DefaultOpen))
    {
        return;
    }

    if(!mesh || mesh->loading)
    {
        InspectorLayout::TextDisabled("Loading the mesh...");
        return;
    }

    if(!mesh->error.empty())
    {
        InspectorLayout::TextLine("The mesh could not be loaded: %s", mesh->error.c_str());
        return;
    }

    if(mesh->levels.empty())
    {
        return;
    }

    const Vector3 extent = mesh->boundsMax - mesh->boundsMin;
    Row("Triangles", std::format("{}", mesh->levels.front().triangles));
    Row("Vertices", std::format("{}", mesh->levels.front().vertices));
    Row("Levels of detail", std::format("{}", mesh->levels.size()));
    Row("Bounds", std::format("{:.3g} x {:.3g} x {:.3g} m", extent.x, extent.y, extent.z));
    Row("Material slots", std::format("{}", mesh->slots.size()));
    Row("Wind", mesh->wind ? "Bends in the wind" : "None");
}

void MeshDetailsPanel::SetDefault(const std::string& slot, const std::optional<std::string>& material)
{
    std::vector<MeshDefaultMaterial> defaults = m_record->defaultMaterials;
    std::erase_if(defaults, [&slot](const MeshDefaultMaterial& entry) { return entry.slot == slot; });

    if(material)
    {
        defaults.push_back({slot, *material});
    }

    // Saved at once (like the material panel's autosave): Engine writes the registry.
    m_defaultsRequest = std::move(defaults);
    m_defaultsPending = true;
}

void MeshDetailsPanel::DrawMaterialSlots(const ProjectAssetRegistry& registry, bool protectedAction,
    const MaterialPreviewRenderer::InteractiveMeshInfo* mesh)
{
    if(!InspectorLayout::CollapsingHeader("Material slots", ImGuiTreeNodeFlags_DefaultOpen))
    {
        return;
    }

    ImGui::TextWrapped("New placements of this mesh use these materials. Objects already in a level keep theirs.");

    if(!mesh || mesh->slots.empty())
    {
        InspectorLayout::TextDisabled(mesh && !mesh->loading ? "No material slots." : "Loading the mesh's slots...");
        return;
    }

    const bool busy = protectedAction || m_defaultsPending || m_defaultsRequest.has_value();
    InspectorLayout::TextDisabled("Pick a slot to show its material in the Fast view.");
    int slotIndex = 0;
    m_selectedSlotIndex = -1;

    for(const auto& [slotID, slotName] : mesh->slots)
    {
        const int index = slotIndex++;

        if(slotID == m_selectedSlot)
        {
            m_selectedSlotIndex = index;
        }

        ImGui::PushID(slotID.c_str());
        const auto current = std::find_if(m_record->defaultMaterials.begin(), m_record->defaultMaterials.end(),
            [&](const MeshDefaultMaterial& entry) { return entry.slot == slotID; });
        std::string label = "Engine default";
        bool missing = false;

        if(current != m_record->defaultMaterials.end())
        {
            const auto id = AssetID::ParseReference(current->material);
            const AssetRecord* record = id ? registry.Find(*id) : nullptr;
            missing = !record || record->type != AssetType::Material;
            label = missing ? "Missing material" : record->relativePath.stem().string();
        }

        const float nameWidth = ImGui::GetContentRegionAvail().x * 0.36f;

        if(ImGui::Selectable(slotName.empty() ? slotID.c_str() : slotName.c_str(), slotID == m_selectedSlot, 0,
            ImVec2(nameWidth, 0.0f)))
        {
            m_selectedSlot = slotID == m_selectedSlot ? std::string() : slotID;
            m_selectedSlotIndex = m_selectedSlot.empty() ? -1 : index;
        }

        ImGui::SetItemTooltip("Show this slot's material in the Fast view (click again for all grey)");
        ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.38f);
        const float clearWidth = ImGui::GetFrameHeight();
        ImGui::BeginDisabled(busy);

        if(missing)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(230, 140, 120, 255));
        }

        InspectorLayout::Button(label.c_str(), ImVec2((std::max)(60.0f, ImGui::GetContentRegionAvail().x - clearWidth -
            ImGui::GetStyle().ItemSpacing.x), 0.0f));

        if(missing)
        {
            ImGui::PopStyleColor();
        }

        ImGui::SetItemTooltip("Drag a material from the Asset Browser here.%s", missing ?
            "\nThe material this slot named is no longer in the project; placements use the engine default." : "");

        if(ImGui::BeginDragDropTarget())
        {
            const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(MaterialDragPayloadType);

            if(payload && payload->IsDelivery() && payload->Data && payload->DataSize == sizeof(MaterialDragPayload) &&
                m_validateMaterial)
            {
                MaterialDragPayload material;
                std::memcpy(&material, payload->Data, sizeof(material));
                std::string error;

                if(const auto record = m_validateMaterial(material, error))
                {
                    SetDefault(slotID, record->id.ToReference());
                }
                else
                {
                    m_status = "Material drop rejected: " + error;
                }
            }

            ImGui::EndDragDropTarget();
        }

        ImGui::SameLine();
        ImGui::BeginDisabled(current == m_record->defaultMaterials.end());

        if(InspectorLayout::Button("x", ImVec2(clearWidth, 0.0f)))
        {
            SetDefault(slotID, std::nullopt);
        }

        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Use the engine default for this slot");
        ImGui::EndDisabled();
        ImGui::PopID();
    }

    DrawSlotUVDefault(protectedAction || m_uvDefaultsPending || m_uvDefaultsRequest.has_value());
}

void MeshDetailsPanel::SetUVDefault(const std::string& slot, const UVTransform& transform)
{
    std::vector<MeshSlotUVTransform> defaults = m_record->defaultUVTransforms;
    std::erase_if(defaults, [&slot](const MeshSlotUVTransform& entry) { return entry.slot == slot; });

    if(!transform.IsIdentity())
    {
        defaults.push_back({slot, transform});
    }

    // Saved at once, like the default materials: Engine writes the registry and the mesh's .meta.
    m_uvDefaultsRequest = std::move(defaults);
    m_uvDefaultsPending = true;
}

void MeshDetailsPanel::DrawSlotUVDefault(bool busy)
{
    // UV tiling per mesh (U2): the selected slot's default texture tiling. Unlike the default materials it is live: every
    // object of this mesh uses it unless the object overrides the slot in the Inspector.
    ImGui::Spacing();

    if(m_selectedSlot.empty())
    {
        InspectorLayout::TextDisabled("Pick a slot to set its default UV tiling.");
        m_uvDraftSlot.clear();
        m_uvEditing = false;
        return;
    }

    const UVTransform* saved = SurfaceUV::FindSlot(m_record->defaultUVTransforms, m_selectedSlot);

    // The fields follow the saved value except during an edit (and until the save of a finished one arrives).
    if(m_uvDraftSlot != m_selectedSlot || (!m_uvEditing && !busy))
    {
        m_uvDraft = saved ? *saved : UVTransform{};
        m_uvDraftSlot = m_selectedSlot;
    }

    InspectorLayout::TextDisabled("Default UV tiling of the selected slot (every object without its own, live):");
    ImGui::BeginDisabled(busy);
    const auto result = DrawUVTransformControls("SlotUVDefault", m_uvDraft, saved != nullptr, "no tiling (1 x 1)",
        ImGui::GetContentRegionAvail().x * 0.36f);
    ImGui::EndDisabled();
    m_uvEditing = result == UVTransformControlResult::Editing;

    if(result == UVTransformControlResult::Committed)
    {
        SetUVDefault(m_selectedSlot, m_uvDraft);
    }
    else if(result == UVTransformControlResult::Reset)
    {
        m_uvDraft = {};
        SetUVDefault(m_selectedSlot, m_uvDraft);
    }
}

void MeshDetailsPanel::OnDefaultUVTransformsCompleted(const std::string& error)
{
    m_uvDefaultsPending = false;

    if(!error.empty())
    {
        m_status = "Default UV tiling not saved: " + error;
    }
}

void MeshDetailsPanel::DrawImport(bool protectedAction)
{
    const bool scroll = std::exchange(m_scrollToImport, false);

    if(scroll)
    {
        ImGui::SetNextItemOpen(true);
    }

    const bool open = InspectorLayout::CollapsingHeader("Import", ImGuiTreeNodeFlags_DefaultOpen);

    if(scroll)
    {
        ImGui::SetScrollHereY(0.0f);
    }

    if(!open)
    {
        return;
    }

    InspectorLayout::Text("Saved policy: %s", ImportPolicyName(m_record->meshImportUnits.mode));
    InspectorLayout::TextLine("%s", m_sourceInfo.c_str());
    ImGui::TextWrapped("FBX defaults to centimetres when unit metadata is omitted.");
    ImGui::BeginDisabled(protectedAction || m_importPending);
    // The import fields share labels with this panel's "Levels of detail" and "Wind" headers; scope their IDs.
    ImGui::PushID("ImportFields");
    DrawMeshImportUnitsFields(m_draft, m_manualScale);
    ImGui::PopID();

    if(m_draft.mode == MeshImportUnitMode::Manual)
    {
        m_draft.scale = double(m_manualScale);
    }
    else
    {
        m_draft.scale = 1.0;
    }

    ImGui::TextWrapped("Applying re-imports the mesh: its geometry, bounds and previews change; objects in levels keep "
        "their transforms. A level that uses this mesh must not be open (open another level first); reload the level "
        "afterwards.");
    const bool changed = HasPendingDraft();

    if(InspectorLayout::Button(changed ? "Apply and Reimport" : "Reimport"))
    {
        m_importRequest = m_draft;
        m_importPending = true;
        m_status = "Re-importing...";
    }

    ImGui::SameLine();
    ImGui::BeginDisabled(!changed);

    if(InspectorLayout::Button("Revert"))
    {
        m_draft = m_record->meshImportUnits;
        m_manualScale = static_cast<float>(m_draft.scale);
    }

    ImGui::EndDisabled();
    ImGui::EndDisabled();
}

void MeshDetailsPanel::OnImportCompleted(const std::string& error)
{
    m_importPending = false;
    m_status = error.empty() ? "Import settings saved and the mesh re-imported. Reload levels that use it." :
        "Import failed: " + error;
}

void MeshDetailsPanel::OnDefaultMaterialsCompleted(const std::string& error)
{
    m_defaultsPending = false;

    if(!error.empty())
    {
        m_status = "Default materials not saved: " + error;
    }
}

void MeshDetailsPanel::DrawLevels(const MaterialPreviewRenderer::InteractiveMeshInfo* mesh)
{
    if(!InspectorLayout::CollapsingHeader("Levels of detail"))
    {
        ImGui::SameLine();
        InspectorLayout::TextDisabled("%s", mesh && !mesh->levels.empty() ? std::format("{} levels", mesh->levels.size()).c_str() :
            LevelModeName(m_record->meshImportUnits.levels));
        return;
    }

    Row("Generation", LevelModeName(m_record->meshImportUnits.levels));
    Row("Bias", std::format("{:+.1f}", m_record->meshImportUnits.levelBias));
    InspectorLayout::TextDisabled("Change these in Import. Pick a level to view in the viewport's LOD list.");

    if(!mesh || mesh->levels.empty())
    {
        return;
    }

    if(ImGui::BeginTable("##Levels", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH))
    {
        ImGui::TableSetupColumn("LOD");
        ImGui::TableSetupColumn("Triangles");
        ImGui::TableSetupColumn("Vertices");
        ImGui::TableSetupColumn("Error (m)");
        ImGui::TableHeadersRow();

        for(size_t level = 0; level < mesh->levels.size(); ++level)
        {
            const auto& entry = mesh->levels[level];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            InspectorLayout::Text("%zu", level);
            ImGui::TableNextColumn();
            InspectorLayout::Text("%zu", entry.triangles);
            ImGui::TableNextColumn();
            InspectorLayout::Text("%zu", entry.vertices);
            ImGui::TableNextColumn();
            InspectorLayout::Text("%.4g", entry.error);
        }

        ImGui::EndTable();
    }
}

void MeshDetailsPanel::DrawWind(const MaterialPreviewRenderer::InteractiveMeshInfo* mesh)
{
    const bool open = InspectorLayout::CollapsingHeader("Wind");

    if(!open)
    {
        ImGui::SameLine();
        InspectorLayout::TextDisabled("%s", WindName(m_record->meshImportUnits.wind));
        return;
    }

    const MeshWindParameters& wind = m_record->meshImportUnits.wind;
    Row("Profile", WindName(wind));

    if(wind.profile != MeshWindProfile::None && wind.profile != MeshWindProfile::Auto)
    {
        Row("Stiffness", std::format("{:.2f}", wind.stiffness));
    }

    if(wind.profile == MeshWindProfile::Foliage)
    {
        Row("Bend", std::format("{:.2f}", wind.bend));
        Row("Branches", std::format("{:.2f}", wind.branches));
        Row("Flutter", std::format("{:.2f}", wind.flutter));
    }

    Row("Imported", mesh && !mesh->levels.empty() ? (mesh->wind ? "Bends in the wind" : "Does not bend") : "-");
    InspectorLayout::TextDisabled("Change the wind in Import. A viewport wind preview arrives in a later stage.");
}
