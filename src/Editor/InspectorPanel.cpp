#include "InspectorPanel.h"
#include "Editor/SliderInput.h"
#include "InspectorNumericDrag.h"
#include "EditorWorkspace.h"
#include "EditorIcons.h"
#include "ColorInputControls.h"
#include "EditorFilesystemCache.h"
#include "Project/ProjectManifest.h"
#include "Math/Math.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/MaterialAssetSerializer.h"
#include "Renderer/Material.h"
#include "Renderer/OpenPBRMaterialParameters.h"
#include "Renderer/Renderer.h"
#include "Scene/MaterialParameterPropagation.h"

#include <utility>
#include <fstream>
#include <iterator>
#include <algorithm>
#include <limits>
#include <exception>
#include <cmath>
#include <cctype>

namespace
{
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
}

const std::optional<MaterialPreviewRequest>& InspectorPanel::GetPreviewRequest()
{
    if(!m_material || !m_record)
    {
        m_previewRequest.reset();
        m_previewDraft.reset();
        m_previewYaw = 0.0f;
        m_previewPitch = 0.0f;
        m_previewOrientationDirty = false;
        return m_previewRequest;
    }

    const std::string identity = m_record->id.ToReference();

    if(m_previewIdentity != identity || m_previewProject != m_projectRoot)
    {
        m_previewYaw = 0.0f;
        m_previewPitch = 0.0f;
        m_previewOrientationDirty = false;
    }

    if(m_previewDraft && m_previewIdentity == identity && m_previewProject == m_projectRoot &&
       EqualMaterials(*m_previewDraft, *m_material))
    {
        if(m_previewRequest)
        {
            m_previewRequest->dependencyRevision = m_previewTextureRefresh;
        }

        if(m_previewRequest && m_previewOrientationDirty)
        {
            m_previewRequest->yaw = m_previewYaw;
            m_previewRequest->pitch = m_previewPitch;
            m_previewRequest->revision = ++m_previewRevision;
            m_previewOrientationDirty = false;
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

        m_previewRequest = MaterialPreviewRequest{
            m_projectRoot, identity, ++m_previewRevision, material.GetGPUData(), m_previewYaw, m_previewPitch};
        m_previewRequest->textures = {m_material->baseColorTexture, m_material->normalTexture,
            m_material->roughnessTexture, m_material->metallicTexture, m_material->armTexture,
            m_material->aoTexture, m_material->heightTexture, MaterialOpacityTexture(*m_material),
            m_material->emissionTexture, m_material->subsurfaceTexture};
        m_previewRequest->dependencyRevision = m_previewTextureRefresh;
        m_previewOrientationDirty = false;
    }
    catch(const std::exception&)
    {
        // Safe idle state until a valid working copy is available again.
    }

    return m_previewRequest;
}

std::optional<std::string> InspectorPanel::TakeMaterialLocateRequest()
{ return std::exchange(m_materialLocateRequest,std::nullopt); }
void InspectorPanel::HandleMaterialLocateItem(std::string_view reference)
{
    if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        m_materialLocateRequest=std::string(reference);
}
void InspectorPanel::DrawSceneObject(const EditorWorkspaceRect& rectangle, const SceneObjectInspectorView& object,
    const std::function<void()>& drawTransformControls,
    const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    bool assignmentPending, const std::string& assignmentStatus,
    const std::function<void()>& drawComponentControls)
{
    if(rectangle.size.x <= 0.0f || rectangle.size.y <= 0.0f)
    {
        return;
    }

    ImGui::SetNextWindowPos(rectangle.position, ImGuiCond_Always);
    ImGui::SetNextWindowSize(rectangle.size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing;

    if(rectangle.size.y < ImGui::GetFrameHeight())
    {
        flags |= ImGuiWindowFlags_NoTitleBar;
    }

    if(ImGui::Begin("Inspector", nullptr, flags))
    {
        EditorWorkspace::KeepCurrentWindowBehindFloatingUI();
        ImGui::TextWrapped("Object: %s", object.name.c_str());
        ImGui::Separator();
        drawTransformControls();

        // Demo scenes have no authored references; retain their runtime asset display.
        if(!object.metadata || !object.meshReference.empty())
        {
            ImGui::Separator();
            DrawSceneAssetTiles(object, paths, registry, assignmentPending);
            DrawSceneMaterialPicker(object, paths, registry, assignmentPending);

            if(!m_materialLocateStatus.empty())
            {
                ImGui::TextWrapped("%s", m_materialLocateStatus.c_str());
            }

            if(!assignmentStatus.empty())
            {
                ImGui::TextWrapped("%s", assignmentStatus.c_str());
            }
        }
        else
        {
            DismissSceneMaterialPicker();
        }

        if(drawComponentControls)
        {
            drawComponentControls();
        }
    }

    ImGui::End();
    ImGui::PopStyleVar(2);
}

namespace
{
    bool DrawScenePreviewTile(float extent, const char* placeholder,
        const std::function<std::optional<D3D12_GPU_DESCRIPTOR_HANDLE>()>& requestImage,
        bool interactive = false, bool selected = false)
    {
        const auto start = ImGui::GetCursorScreenPos();
        bool pressed = false;

        if(interactive)
        {
            pressed = ImGui::InvisibleButton("##PreviewTile", ImVec2(extent, extent));
        }
        else
        {
            ImGui::Dummy(ImVec2(extent, extent));
        }

        if(!ImGui::IsItemVisible())
        {
            return false;
        }

        const ImVec2 end(start.x + extent, start.y + extent);
        auto* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(start, end, IM_COL32(55, 55, 55, 255));
        const auto image = requestImage();

        if(image)
        {
            draw->AddImage(static_cast<ImTextureID>(image->ptr), start, end);
        }
        else
        {
            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(start.x + 6.0f, start.y + 6.0f),
                IM_COL32(190, 190, 190, 255), placeholder, nullptr, extent - 12.0f);
        }

        const ImVec2 cornerStart(end.x - 22.0f, end.y - 18.0f);
        draw->AddRectFilled(cornerStart, end, IM_COL32(35, 35, 35, 230));
        draw->AddText(ImVec2(cornerStart.x + 4.0f, cornerStart.y), IM_COL32(200, 200, 200, 255), "...");

        if(selected)
        {
            draw->AddRect(start, end, IM_COL32(110, 175, 255, 255), 0.0f, 0, 2.0f);
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s", interactive ? "Choose material for this slot." : "Selection controls will be available later.");
        }

        return pressed;
    }
}

void InspectorPanel::ReleaseSceneObjectPreview()
{
    if(m_thumbnailRenderer && m_meshThumbnailTicket)
    {
        m_thumbnailRenderer->DiscardMeshThumbnail(m_meshThumbnailTicket,
            MaterialPreviewRenderer::MeshThumbnailConsumer::SceneInspector);
    }

    m_meshThumbnailTicket = 0;
    m_meshThumbnailReference.clear();
    m_meshThumbnailProject.clear();
    m_meshThumbnailValidation = {};
}

std::optional<D3D12_GPU_DESCRIPTOR_HANDLE> InspectorPanel::GetSceneMeshThumbnail(
    const ProjectPaths& paths, const ProjectAssetRegistry& registry, const std::string& reference)
{
    const auto id = AssetID::ParseReference(reference);
    const auto* record = id ? registry.Find(*id) : nullptr;

    if(!m_thumbnailRenderer || !record || record->type != AssetType::Mesh ||
        ResolveAvailability(paths, registry, *id) != AssetAvailability::Available)
    {
        ReleaseSceneObjectPreview();
        return std::nullopt;
    }

    const auto now = std::chrono::steady_clock::now();

    if(now >= m_meshThumbnailValidation)
    {
        if(m_meshThumbnailTicket && !m_thumbnailRenderer->IsMeshThumbnailRequestCurrent(m_meshThumbnailTicket))
        {
            ReleaseSceneObjectPreview();
        }

        std::string error;
        m_thumbnailRenderer->RequestMeshThumbnail(paths, registry, *id, m_meshThumbnailTicket, error,
            MaterialPreviewRenderer::MeshThumbnailConsumer::SceneInspector);
        m_meshThumbnailReference = reference;
        m_meshThumbnailProject = paths.GetRoot();
        m_meshThumbnailValidation = now + std::chrono::milliseconds(m_meshThumbnailTicket ? 2000 : 250);
    }

    const auto image = m_thumbnailRenderer->GetMeshThumbnailImage(m_meshThumbnailTicket);
    return image ? std::optional<D3D12_GPU_DESCRIPTOR_HANDLE>(image->srv) : std::nullopt;
}

void InspectorPanel::DrawSceneAssetTiles(const SceneObjectInspectorView& object,
    const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool assignmentPending)
{
    if(m_meshThumbnailReference != object.meshReference || m_meshThumbnailProject != paths.GetRoot())
    {
        ReleaseSceneObjectPreview();
    }

    const float extent = (std::max)(16.0f, (std::min)(128.0f, ImGui::GetContentRegionAvail().x));
    ImGui::TextUnformatted("Mesh");
    const auto meshID = AssetID::ParseReference(object.meshReference);
    const char* meshPlaceholder = object.meshResidency == SceneMeshResidency::Pending ? "Pending / unavailable" :
        object.mesh == "No mesh" ? "No mesh" :
        meshID ? "Pending / unavailable" : "Built-in / runtime mesh";
    DrawScenePreviewTile(extent, meshPlaceholder, [&]()
    {
        return GetSceneMeshThumbnail(paths, registry, object.meshReference);
    });
    ImGui::TextWrapped("%s", object.mesh.c_str());

    if(!object.levelTriangles.empty())
    {
        ImGui::TextDisabled("Level of detail %zu of %zu", object.drawnLevel, object.levelTriangles.size() - 1);

        for(std::size_t level = 0; level < object.levelTriangles.size(); ++level)
        {
            ImGui::TextDisabled("%s LOD %zu: %zu triangles", level == object.drawnLevel ? ">" : " ", level,
                object.levelTriangles[level]);
        }
    }

    ImGui::Spacing();
    ImGui::Separator();

    if(object.meshResidency == SceneMeshResidency::Pending && !object.materialSlotMetadataAvailable)
    {
        ImGui::TextUnformatted("Materials");
        ImGui::TextDisabled("Mesh metadata unavailable. Authored overrides are retained.");
        ImGui::TextWrapped("Fallback: %s", object.material.c_str());
        if(object.metadata) HandleMaterialLocateItem(object.metadata->materialReference);

        if(object.metadata)
        {
            for(const auto& [slotID, reference] : object.metadata->materialSlotBindings)
            {
                const auto id = AssetID::ParseReference(reference);
                const auto* record = id ? registry.Find(*id) : nullptr;
                const auto materialName = record && record->type == AssetType::Material ?
                    record->relativePath.stem().generic_string() : "Unavailable: " + reference;
                ImGui::TextWrapped("Override %s: %s", slotID.c_str(), materialName.c_str());
                HandleMaterialLocateItem(reference);
            }
        }

        return;
    }

    if (object.meshResidency == SceneMeshResidency::Pending)
    {
        ImGui::TextDisabled("Geometry pending; using retained mesh-slot metadata.");

        if (object.metadata)
        {
            for (const auto& [slotID, reference] : object.metadata->materialSlotBindings)
            {
                const bool known = std::any_of(object.materialSlots.begin(), object.materialSlots.end(),
                    [&](const auto& slot) { return slot.id == slotID; });

                if (!known)
                {
                    ImGui::TextWrapped("Unrecognized authored override %s: %s (retained; requires compatible mesh metadata)",
                        slotID.c_str(), reference.c_str());
                    HandleMaterialLocateItem(reference);
                }
            }
        }
    }

    if(object.materialSlots.size() > 1)
    {
        ImGui::Text("Materials (%zu)", object.materialSlots.size());
        const bool interactive = object.metadata.has_value() && !assignmentPending && !m_slotAssignmentPending;
        const auto selectedSlot = DrawCompactMaterialSlots(object, interactive);

        if(selectedSlot)
        {
            OpenSceneMaterialPicker(object, paths, *selectedSlot);
        }

        return;
    }

    ImGui::TextUnformatted("Materials");

    if(object.materialSlots.empty())
    {
        ImGui::TextDisabled("No material slots available.");
        return;
    }

    std::optional<std::string> selectedSlot;

    for(const auto& slot : object.materialSlots)
    {
        ImGui::PushID(slot.id.c_str());
        ImGui::Spacing();
        ImGui::TextWrapped("%s", slot.name.c_str());
        const auto materialID = AssetID::ParseReference(slot.materialReference);
        const char* materialPlaceholder = !slot.available ? "Unavailable" :
            materialID ? "Pending / unavailable" : object.metadata ? "Default material" : "Runtime material";
        const bool pressed = DrawScenePreviewTile(extent, materialPlaceholder,
            [&]() -> std::optional<D3D12_GPU_DESCRIPTOR_HANDLE>
        {
            if(!m_thumbnailRenderer || !slot.available || !materialID)
            {
                return std::nullopt;
            }

            std::string error;
            m_thumbnailRenderer->RequestSavedMaterialThumbnail(paths, registry, *materialID, error);
            const auto image = m_thumbnailRenderer->GetSavedMaterialThumbnailImage(paths, *materialID);
            return image ? std::optional<D3D12_GPU_DESCRIPTOR_HANDLE>(image->srv) : std::nullopt;
        }, object.metadata.has_value() && !assignmentPending && !m_slotAssignmentPending);

        HandleMaterialLocateItem(slot.materialReference);
        if(pressed)
        {
            selectedSlot = slot.id;
        }

        ImGui::TextWrapped("%s", slot.materialName.c_str());
        HandleMaterialLocateItem(slot.materialReference);
        ImGui::TextDisabled("%s", slot.explicitBinding ? "Explicit slot override" : "Inherited fallback");
        ImGui::PopID();
    }

    if(selectedSlot)
    {
        OpenSceneMaterialPicker(object, paths, *selectedSlot);
    }
}

std::optional<std::string> InspectorPanel::DrawCompactMaterialSlots(
    const SceneObjectInspectorView& object, bool interactive)
{
    if(!ImGui::BeginTable("ObjectMaterialSlots", 3, ImGuiTableFlags_SizingStretchProp))
    {
        return std::nullopt;
    }

    ImGui::TableSetupColumn("Slot", ImGuiTableColumnFlags_WidthStretch, 0.35f);
    ImGui::TableSetupColumn("Material", ImGuiTableColumnFlags_WidthStretch, 0.65f);
    ImGui::TableSetupColumn("Binding", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Override").x);
    std::optional<std::string> selectedSlot;
    size_t slotIndex = 0;

    for(const auto& slot : object.materialSlots)
    {
        ImGui::PushID(slot.id.c_str());
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        const auto label = slot.name.empty() ? "Slot " + std::to_string(slotIndex) : slot.name;
        ImGui::TextUnformatted(label.c_str());

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s", label.c_str());
        }

        ImGui::TableNextColumn();

        if(!interactive)
        {
            ImGui::BeginDisabled();
        }

        const auto materialName = slot.materialName.empty() ? std::string("Unavailable material") : slot.materialName;

        if(ImGui::Button(materialName.c_str(), ImVec2(-1.0f, 0.0f)))
        {
            selectedSlot = slot.id;
        }

        HandleMaterialLocateItem(slot.materialReference);
        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s\nClick to choose a material for this slot. Right-click to locate it in Asset Browser.", materialName.c_str());
        }

        if(!interactive)
        {
            ImGui::EndDisabled();
        }

        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", slot.explicitBinding ? "Override" : "Fallback");
        ImGui::PopID();
        ++slotIndex;
    }

    ImGui::EndTable();
    return selectedSlot;
}

void InspectorPanel::OpenSceneMaterialPicker(const SceneObjectInspectorView& object, const ProjectPaths& paths,
    const std::string& slotID)
{
    DismissSceneMaterialPicker();
    m_materialPickerObject = object.metadata;
    m_materialPickerProject = paths.GetRoot();
    m_materialPickerSlot = slotID;
    m_materialSearch.fill(0);

    ImGui::OpenPopup("SceneMaterialSlotPicker");
}

void InspectorPanel::DismissSceneMaterialPicker()
{
    m_materialPickerObject.reset();
    m_materialPickerSlot.clear();
    m_materialPickerProject.clear();
    m_materialPickerStatus.clear();

    m_slotAssignmentRequest.reset();
    m_slotAssignmentPending = false;
    m_closeSlotPicker = false;
}

std::optional<InspectorPanel::SlotAssignmentRequest> InspectorPanel::TakeSlotAssignmentRequest()
{
    return std::exchange(m_slotAssignmentRequest, std::nullopt);
}

void InspectorPanel::OnSlotAssignmentCompleted(const SceneObjectMetadata& selection, const std::string& slotID,
    bool succeeded, const std::string& message)
{
    if(!m_materialPickerObject || !m_slotAssignmentPending || slotID != m_materialPickerSlot ||
        selection.runtimeIdentity != m_materialPickerObject->runtimeIdentity ||
        selection.sceneID != m_materialPickerObject->sceneID || selection.objectID != m_materialPickerObject->objectID ||
        selection.structureRevision != m_materialPickerObject->structureRevision)
    {
        return;
    }

    m_slotAssignmentPending = false;
    m_materialPickerStatus = message;
    m_closeSlotPicker = succeeded;
}

bool InspectorPanel::MaterialPickerMatches(const SceneObjectInspectorView& object, const ProjectPaths& paths) const
{
    if(!object.metadata || !m_materialPickerObject || m_materialPickerProject != paths.GetRoot())
    {
        return false;
    }

    const auto& current = *object.metadata;
    const auto& opened = *m_materialPickerObject;
    const bool sameObject = current.runtimeIdentity == opened.runtimeIdentity && current.sceneID == opened.sceneID &&
        current.objectID == opened.objectID && current.runtimeIndex == opened.runtimeIndex &&
        current.structureRevision == opened.structureRevision;
    const bool sameBindings = current.meshReference == opened.meshReference &&
        current.materialReference == opened.materialReference && current.materialSlotBindings == opened.materialSlotBindings;

    return sameObject && sameBindings && std::any_of(object.materialSlots.begin(), object.materialSlots.end(),
        [&](const auto& slot) { return slot.id == m_materialPickerSlot; });
}

void InspectorPanel::RequestSlotMaterial(const SceneObjectInspectorView& object, const ProjectPaths& paths,
    const ProjectAssetRegistry& registry, const std::optional<AssetID>& materialID)
{
    if(m_slotAssignmentPending || !MaterialPickerMatches(object, paths))
    {
        m_materialPickerStatus = "Object, mesh, or slot changed. Reopen the material picker.";
        return;
    }

    const auto meshID = AssetID::ParseReference(object.meshReference);
    const auto* meshRecord = meshID ? registry.Find(*meshID) : nullptr;

    if(meshID && (!meshRecord || meshRecord->type != AssetType::Mesh ||
        ProjectAssetResolver::Resolve(paths, registry, *meshID).status != AssetAvailability::Available))
    {
        m_materialPickerStatus = "The selected mesh asset is no longer available.";
        return;
    }

    if(materialID)
    {
        const auto* record = registry.Find(*materialID);

        if(!record || record->type != AssetType::Material ||
            ProjectAssetResolver::Resolve(paths, registry, *materialID).status != AssetAvailability::Available)
        {
            m_materialPickerStatus = "The selected material asset is no longer available.";
            return;
        }
    }

    m_slotAssignmentRequest = SlotAssignmentRequest{*m_materialPickerObject, m_materialPickerSlot, materialID};
    m_slotAssignmentPending = true;
    m_materialPickerStatus = "Applying material slot...";
}

void InspectorPanel::DrawSlotMaterialGrid(const SceneObjectInspectorView& object, const SceneMaterialSlotInspectorView& slot,
    const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    const auto lowercase = [](unsigned char character) { return static_cast<char>(std::tolower(character)); };
    std::string search(m_materialSearch.data());
    std::transform(search.begin(), search.end(), search.begin(), lowercase);
    m_materialChoices = registry.GetAssets(AssetType::Material);
    std::sort(m_materialChoices.begin(), m_materialChoices.end(), [](const auto& left, const auto& right)
    {
        return left.relativePath < right.relativePath;
    });

    if(!ImGui::BeginTable("SlotMaterialGrid", 2, ImGuiTableFlags_SizingStretchSame))
    {
        return;
    }

    size_t matching = 0;
    size_t thumbnailRequests = 0;

    for(const auto& record : m_materialChoices)
    {
        std::string filtered = record.relativePath.generic_string();
        std::transform(filtered.begin(), filtered.end(), filtered.begin(), lowercase);

        if(filtered.find(search) == std::string::npos)
        {
            continue;
        }

        ++matching;
        ImGui::TableNextColumn();
        const auto reference = record.id.ToReference();
        const bool selected = slot.materialReference == reference;
        ImGui::PushID(reference.c_str());
        const float extent = (std::max)(32.0f, (std::min)(120.0f, ImGui::GetContentRegionAvail().x));
        const bool pressed = DrawScenePreviewTile(extent, "Pending / unavailable",
            [&]() -> std::optional<D3D12_GPU_DESCRIPTOR_HANDLE>
        {
            if(!m_thumbnailRenderer || thumbnailRequests++ >= MaterialPreviewRenderer::kThumbnailCapacity)
            {
                return std::nullopt;
            }

            std::string error;
            m_thumbnailRenderer->RequestSavedMaterialThumbnail(paths, registry, record.id, error);
            const auto image = m_thumbnailRenderer->GetSavedMaterialThumbnailImage(paths, record.id);
            return image ? std::optional<D3D12_GPU_DESCRIPTOR_HANDLE>(image->srv) : std::nullopt;
        }, true, selected);
        ImGui::TextWrapped("%s", record.relativePath.stem().generic_string().c_str());

        if(selected)
        {
            ImGui::TextDisabled("%s", slot.explicitBinding ? "Current override" : "Current fallback");
        }

        if(pressed)
        {
            RequestSlotMaterial(object, paths, registry, record.id);
        }

        ImGui::PopID();
    }

    ImGui::EndTable();

    if(matching == 0)
    {
        ImGui::TextDisabled("No matching registered materials.");
    }
}

void InspectorPanel::DrawSceneMaterialPicker(const SceneObjectInspectorView& object,
    const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool assignmentPending)
{
    ImGui::SetNextWindowSize(ImVec2(360.0f, 480.0f), ImGuiCond_Appearing);

    if(!ImGui::BeginPopup("SceneMaterialSlotPicker"))
    {
        if(!m_slotAssignmentPending)
        {
            DismissSceneMaterialPicker();
        }

        return;
    }

    if(m_closeSlotPicker || !MaterialPickerMatches(object, paths) || ImGui::IsKeyPressed(ImGuiKey_Escape))
    {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        DismissSceneMaterialPicker();
        return;
    }

    const auto selectedSlot = std::find_if(object.materialSlots.begin(), object.materialSlots.end(),
        [&](const auto& slot) { return slot.id == m_materialPickerSlot; });
    ImGui::TextWrapped("Material: %s", selectedSlot->name.c_str());
    ImGui::TextWrapped("Current: %s", selectedSlot->materialName.c_str());
    ImGui::TextDisabled("%s", selectedSlot->explicitBinding ? "Explicit override" : "Inherited fallback");

    if(!m_materialPickerStatus.empty())
    {
        ImGui::TextWrapped("%s", m_materialPickerStatus.c_str());
    }

    const bool blocked = assignmentPending || m_slotAssignmentPending;

    if(blocked)
    {
        ImGui::BeginDisabled();
    }

    if(ImGui::Button("Use fallback material"))
    {
        RequestSlotMaterial(object, paths, registry, std::nullopt);
    }

    ImGui::SameLine();

    if(ImGui::Button("Close"))
    {
        ImGui::CloseCurrentPopup();
    }

    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##SlotMaterialSearch", "Search materials...", m_materialSearch.data(), m_materialSearch.size());
    ImGui::Separator();

    if(ImGui::BeginChild("SlotMaterialChoices", ImVec2(0.0f, 0.0f)))
    {
        DrawSlotMaterialGrid(object, *selectedSlot, paths, registry);
    }

    ImGui::EndChild();

    if(blocked)
    {
        ImGui::EndDisabled();
    }

    ImGui::EndPopup();
}

void InspectorPanel::Draw(
    const EditorWorkspaceRect& rectangle,
    const ProjectPaths& paths,
    const ProjectAssetRegistry& registry,
    const std::optional<MaterialPreviewImage>& preview,
    bool protectedAction)
{
    m_texturePickerDrawn = false;

    if(protectedAction)
    {
        DismissTexturePicker();
    }

    if(rectangle.size.x <= 0.0f || rectangle.size.y <= 0.0f)
    {
        DismissTexturePicker();
        return;
    }

    ImGui::SetNextWindowPos(rectangle.position, ImGuiCond_Always);
    ImGui::SetNextWindowSize(rectangle.size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing;

    if(m_material)
    {
        flags |= ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    }

    // ImGui otherwise enforces title-bar height even when the assigned panel is smaller.
    if(rectangle.size.y < ImGui::GetFrameHeight())
    {
        flags |= ImGuiWindowFlags_NoTitleBar;
    }

    if(ImGui::Begin("Inspector", nullptr, flags))
    {
        EditorWorkspace::KeepCurrentWindowBehindFloatingUI();
        const bool materialLayout = m_material.has_value();
        const ImVec2 available = ImGui::GetContentRegionAvail();
        const float spacing = ImGui::GetStyle().ItemSpacing.y;
        const float labelHeight = ImGui::GetTextLineHeightWithSpacing();
        const float previewSize = (std::max)(0.0f, (std::min)(available.x,
            available.y * 0.45f - labelHeight - spacing * 2.0f));

        if(materialLayout)
        {
            const float propertiesHeight = (std::max)(1.0f,
                available.y - previewSize - labelHeight - spacing * 2.0f - 1.0f);
            ImGui::BeginChild("Material Properties", ImVec2(0.0f, propertiesHeight));
        }

        if(ImGui::Button("Refresh"))
        {
            m_refreshRequested = true;
        }

        if(m_record)
        {
            const auto name = m_record->relativePath.stem().string();
            const auto path = m_record->relativePath.generic_string();
            ImGui::TextWrapped("%s: %s", m_record->type == AssetType::AcousticMaterial ? "Acoustic Material" : "Material", name.c_str());
            ImGui::TextWrapped("Path: %s", path.c_str());
        }

        if(m_material)
        {
            const MaterialAssetData before = *m_material;
            DrawMaterial(paths, registry);

            if(!EqualMaterials(before, *m_material))
            {
                m_lastPropertyChangeTime = ImGui::GetTime();
                m_saveScheduled = HasUnsavedChanges() && !m_externalConflict;
                m_persistenceState = m_externalConflict ? PersistenceState::Failed : PersistenceState::Waiting;

                if(!m_externalConflict)
                {
                    m_status.clear();
                }
            }

            if(!HasUnsavedChanges())
            {
                m_saveScheduled = false;
                m_persistenceState = m_externalConflict ? PersistenceState::Failed : PersistenceState::Saved;
            }

            // Do not write during mouse dragging. Text focus alone must not prevent an idle save.
            const bool settled = ImGui::GetTime() - m_lastPropertyChangeTime >= 0.4;

            if(m_saveScheduled && settled && !protectedAction && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
            {
                Save(paths, registry);
            }

            switch(m_persistenceState)
            {
            case PersistenceState::Saved:
                ImGui::TextUnformatted("Saved");
                break;
            case PersistenceState::Waiting:
                ImGui::TextUnformatted("Unsaved changes");
                break;
            case PersistenceState::Saving:
                ImGui::TextUnformatted("Saving...");
                break;
            case PersistenceState::Failed:
                ImGui::TextUnformatted("Save failed - working values retained");

                if(ImGui::Button("Retry"))
                {
                    Save(paths, registry);
                }

                break;
            }

            ImGui::TextWrapped("%s", m_status.c_str());
        }
        else if(m_acousticMaterial)
        {
            DrawAcousticMaterial(paths, registry, protectedAction);
        }
        else if(!m_textureImportTargets.empty())
        {
            DrawTextureImport(paths, registry, protectedAction);
        }
        else
        {
            ImGui::TextWrapped("%s", m_status.c_str());
        }

        if(materialLayout)
        {
            ImGui::EndChild();
            ImGui::Separator();
            ImGui::TextUnformatted("Material Preview");
            const auto& request = GetPreviewRequest();
            const ImVec2 remaining = ImGui::GetContentRegionAvail();
            const float size = (std::max)(0.0f, (std::min)(previewSize,
                (std::min)(remaining.x, remaining.y)));

            if(size > 0.0f)
            {
                if(preview && request && preview->srv.ptr != 0 &&
                   preview->projectRoot == request->projectRoot &&
                   preview->materialIdentity == request->materialIdentity)
                {
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (remaining.x - size) * 0.5f);
                    ImGui::PushID(request->materialIdentity.c_str());
                    ImGui::InvisibleButton("Preview Rotation", ImVec2(size, size), ImGuiButtonFlags_MouseButtonLeft);
                    ImGui::GetWindowDrawList()->AddImage(static_cast<ImTextureID>(preview->srv.ptr),
                        ImGui::GetItemRectMin(), ImGui::GetItemRectMax());

                    if(ImGui::IsItemHovered() || ImGui::IsItemActive())
                    {
                        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
                    }

                    const float previousYaw = m_previewYaw;
                    const float previousPitch = m_previewPitch;

                    if(ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                    {
                        m_previewYaw = 0.0f;
                        m_previewPitch = 0.0f;
                    }
                    else if(ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left))
                    {
                        const ImVec2 delta = ImGui::GetIO().MouseDelta;

                        if(std::isfinite(delta.x) && std::isfinite(delta.y))
                        {
                            // Radians per logical mouse pixel, independent of frame time.
                            constexpr float sensitivity = 0.01f;
                            constexpr float twoPi = 6.28318530718f;
                            // With the fixed camera looking toward +Z, subtract mouse
                            // deltas so the visible surface follows the screen-space drag.
                            m_previewYaw = std::remainder(m_previewYaw - delta.x * sensitivity, twoPi);
                            m_previewPitch = std::clamp(m_previewPitch - delta.y * sensitivity, -1.4f, 1.4f);
                        }
                    }

                    if(previousYaw != m_previewYaw || previousPitch != m_previewPitch)
                    {
                        m_previewOrientationDirty = true;
                    }

                    ImGui::PopID();
                }
                else
                {
                    ImGui::TextWrapped("Preview unavailable or pending.");
                }
            }
        }
    }

    ImGui::End();
    ImGui::PopStyleVar(2);

    if(!m_texturePickerDrawn)
    {
        DismissTexturePicker();
    }

    if(m_showConflictConfirmation && !protectedAction && !ImGui::IsPopupOpen("External material changes"))
    {
        ImGui::OpenPopup("External material changes");
    }

    bool conflictOpen = true;

    if(ImGui::BeginPopupModal("External material changes", &conflictOpen, ImGuiWindowFlags_AlwaysAutoResize))
    {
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
}

void InspectorPanel::LoadSelection(
    const std::filesystem::path& selection,
    const ProjectPaths& paths,
    const ProjectAssetRegistry& registry,
    const std::vector<std::filesystem::path>& additionalTextures)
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
    m_acousticMaterial.reset();
    m_savedAcousticMaterial.reset();
    m_savedAcousticBytes.clear();
    m_textureImportTargets.clear();
    m_textureImportSelection.clear();
    m_textureImportTouched = {};
    m_textureImportStatus.clear();
    m_status = "No asset or scene object selected.";

    if(selection.empty())
    {
        return;
    }

    // M-13: a registered texture shows its import settings.
    const auto selectionRelative = selection.lexically_relative(paths.GetRoot()).lexically_normal();
    const auto textures = registry.GetAssets(AssetType::Texture);
    const bool textureSelected = std::any_of(textures.begin(), textures.end(), [&](const AssetRecord& record)
    {
        return record.relativePath.lexically_normal() == selectionRelative;
    });

    if(textureSelected)
    {
        std::vector<std::filesystem::path> textureSelection{selection};
        textureSelection.insert(textureSelection.end(), additionalTextures.begin(), additionalTextures.end());
        LoadTextureImportSelection(textureSelection, paths, registry);

        if(!m_textureImportTargets.empty())
        {
            return;
        }
    }

    if(_wcsicmp(selection.extension().c_str(), std::wstring(AcousticMaterials::FileExtension).c_str()) == 0)
    {
        LoadAcousticSelection(selection, paths, registry);
        return;
    }

    if(selection.extension() != ".material")
    {
        m_status = "Select a registered .material asset to inspect its serialized properties.";
        return;
    }

    std::error_code error;

    if(std::filesystem::is_directory(selection, error))
    {
        m_status = "Directories cannot be inspected as materials.";
        return;
    }

    const auto relative = selection.lexically_relative(paths.GetRoot()).lexically_normal();

    for(const auto& record : registry.GetAssets(AssetType::Material))
    {
        if(record.relativePath.lexically_normal() == relative)
        {
            m_record = record;
            break;
        }
    }

    if(!m_record)
    {
        m_status = "This .material file is not registered in the live project asset registry.";
        return;
    }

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

        return;
    }

    std::string before;

    if(!ReadMaterialBytes(resolution.resolvedPath, before))
    {
        m_status = "Cannot read the material file.";
        return;
    }

    MaterialAssetData material;

    if(!MaterialAssetSerializer::LoadFromFile(resolution.resolvedPath, material, &m_status))
    {
        return;
    }

    std::string after;

    if(!ReadMaterialBytes(resolution.resolvedPath, after) || before != after)
    {
        m_status = "Material changed during loading. Refresh to retry.";
        return;
    }

    m_savedBytes = std::move(after);
    m_savedMaterial = material;
    m_material = std::move(material);
    m_status.clear();
}

void InspectorPanel::LoadAcousticSelection(const std::filesystem::path& selection, const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    const AssetRecord* record = registry.FindByPath(selection.lexically_relative(paths.GetRoot()).lexically_normal());

    if(!record || record->type != AssetType::AcousticMaterial)
    {
        m_status = "This .acousticmaterial file is not registered in the project asset registry.";
        return;
    }

    m_record = *record;
    const auto resolution = ProjectAssetResolver::Resolve(paths, registry, record->id);

    if(resolution.status != AssetAvailability::Available)
    {
        m_status = "The acoustic material file is missing or unavailable.";
        return;
    }

    std::string bytes;
    AcousticMaterialData material;

    // Corrupted or out-of-range data is reported and left alone: nothing can be saved over it from here.
    if(!ReadMaterialBytes(resolution.resolvedPath, bytes))
    {
        m_status = "Cannot read the acoustic material file.";
        return;
    }

    if(!AcousticMaterials::LoadFromFile(resolution.resolvedPath, material, &m_status))
    {
        m_status = "This acoustic material can't be edited: " + m_status;
        return;
    }

    m_savedAcousticBytes = std::move(bytes);
    m_savedAcousticMaterial = material;
    m_acousticMaterial = material;
    m_status.clear();
}

void InspectorPanel::DrawAcousticMaterial(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool protectedAction)
{
    constexpr InspectorDragSpec UnitInterval{0.005f, 0.0f, 1.0f, true, "%.4g"};
    const AcousticMaterialData before = *m_acousticMaterial;
    AcousticMaterialData& material = *m_acousticMaterial;

    const auto drawBands = [&](const char* title, std::array<float, 3>& bands)
    {
        ImGui::SeparatorText(title);
        ImGui::PushID(title);
        InspectorDragFloats("Low frequency", &bands[0], 1, UnitInterval);
        InspectorDragFloats("Mid frequency", &bands[1], 1, UnitInterval);
        InspectorDragFloats("High frequency", &bands[2], 1, UnitInterval);
        ImGui::PopID();
    };

    drawBands("Absorption", material.absorption);
    drawBands("Transmission", material.transmission);
    ImGui::SeparatorText("Scattering");
    InspectorDragFloats("Scattering", &material.scattering, 1, UnitInterval);

    // Anything out of range or non-finite never reaches the draft.
    if(!AcousticMaterials::Validate(material, &m_status))
    {
        material = AcousticMaterials::Validate(before) ? before : *m_savedAcousticMaterial;
    }
    else if(!(material == before))
    {
        m_lastPropertyChangeTime = ImGui::GetTime();
        m_saveScheduled = HasUnsavedChanges() && !m_externalConflict;
        m_persistenceState = m_externalConflict ? PersistenceState::Failed : PersistenceState::Waiting;

        if(!m_externalConflict)
        {
            m_status.clear();
        }
    }

    if(!HasUnsavedChanges())
    {
        m_saveScheduled = false;
        m_persistenceState = m_externalConflict ? PersistenceState::Failed : PersistenceState::Saved;
    }

    const bool settled = ImGui::GetTime() - m_lastPropertyChangeTime >= 0.4;

    if(m_saveScheduled && settled && !protectedAction && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        Save(paths, registry);
    }

    ImGui::Separator();
    ImGui::TextUnformatted(m_persistenceState == PersistenceState::Saved ? "Saved" :
        m_persistenceState == PersistenceState::Failed ? "Save failed - working values retained" : "Unsaved changes");

    if(m_persistenceState == PersistenceState::Failed && ImGui::Button("Retry"))
    {
        Save(paths, registry);
    }

    ImGui::TextWrapped("%s", m_status.c_str());
    ImGui::TextDisabled("Used the next time Play starts.");
}

bool InspectorPanel::SaveAcousticMaterial(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool overwriteConflict)
{
    const auto resolution = m_record ? ProjectAssetResolver::Resolve(paths, registry, m_record->id) : AssetResolution{};
    std::string current;

    if(!m_record || resolution.status != AssetAvailability::Available || !ReadMaterialBytes(resolution.resolvedPath, current))
    {
        m_status = "The acoustic material file is missing or unavailable.";
        m_persistenceState = PersistenceState::Failed;
        return false;
    }

    if(current != m_savedAcousticBytes && !overwriteConflict)
    {
        m_status = "This acoustic material changed outside the Inspector.";
        m_externalConflict = true;
        m_showConflictConfirmation = true;
        m_persistenceState = PersistenceState::Failed;
        return false;
    }

    if(!AcousticMaterials::SaveToFile(*m_acousticMaterial, resolution.resolvedPath, &m_status) ||
        !ReadMaterialBytes(resolution.resolvedPath, m_savedAcousticBytes))
    {
        m_persistenceState = PersistenceState::Failed;
        return false;
    }

    m_savedAcousticMaterial = m_acousticMaterial;
    m_externalConflict = false;
    m_showConflictConfirmation = false;
    m_persistenceState = PersistenceState::Saved;
    m_status.clear();
    return true;
}

namespace
{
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
}

void InspectorPanel::DrawMaterial(
    const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    auto& material = *m_material;
    int detail = static_cast<int>(material.surfaceDetailMode);

    // OpenPBR Surface parameters (OpenPBR 1.1.2), grouped as the specification groups them. Weights, colors and
    // roughnesses are clamped to [0, 1] (typed values too); IORs only stay positive. The optional layers (coat, fuzz,
    // thin film) start collapsed while their weight is 0.
    constexpr InspectorDragSpec unitIntervalDrag{0.005f, 0.0f, 1.0f, true, "%.4f"};
    constexpr InspectorDragSpec iorDrag{0.005f, 1.0f, 3.0f, false, "%.4f"};

    // The layer-map slot rows sit beside their parameters, with the same IDs as the Texture references rows.
    const bool selectionValid = TextureSelectionValid(paths, registry);
    const auto rootID = m_projectRoot.generic_string();
    const auto drawLayerMap = [&](const char* label, TextureSlot slot, std::optional<std::string>& reference,
        const char* channels)
    {
        ImGui::PushID(rootID.c_str());
        ImGui::PushID(m_record->id.ToString().c_str());
        ImGui::PushID(static_cast<int>(m_texturePickerGeneration));
        DrawTextureReference(label, slot, reference, paths, registry, selectionValid);
        ImGui::PopID();
        ImGui::PopID();
        ImGui::PopID();

        if(reference)
        {
            ImGui::TextDisabled("%s", channels);
        }
    };

    ImGui::SeparatorText("Base");
    ColorInputControls::LinearColorEdit("Base color", material.baseColor.data());
    InspectorDragFloats("Base weight", &material.baseWeight, 1, unitIntervalDrag);
    InspectorDragFloats("Metalness", &material.metallic, 1, unitIntervalDrag);
    InspectorDragFloats("Diffuse roughness", &material.diffuseRoughness, 1, unitIntervalDrag);

    DrawSubsurface(material);

    ImGui::SeparatorText("Specular");
    InspectorDragFloats("Roughness", &material.roughness, 1, unitIntervalDrag);

    if(InspectorDragFloats("IOR", &material.ior, 1, iorDrag) != InspectorDragResult::Idle)
    {
        material.ior = (std::max)(material.ior, (std::numeric_limits<float>::min)());
    }

    // specular_weight may exceed 1: it scales the normal-incidence reflectivity, which the shaders clamp to 1.
    constexpr InspectorDragSpec specularWeightDrag{0.005f, 0.0f, 2.0f, false, "%.4f"};

    if(InspectorDragFloats("Specular weight", &material.specularWeight, 1, specularWeightDrag) !=
       InspectorDragResult::Idle)
    {
        material.specularWeight = (std::max)(material.specularWeight, 0.0f);
    }

    ColorInputControls::LinearColorEdit("Specular color", material.specularColor.data());

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Tints the dielectric highlight. On metals it is the edge color near grazing angles.");
    }

    InspectorDragFloats("Anisotropy", &material.anisotropy, 1, unitIntervalDrag);
    constexpr InspectorDragSpec rotationDrag{0.5f, -180.0f, 180.0f, false, "%.1f deg"};
    InspectorDragFloats("Anisotropy rotation", &material.anisotropyRotationDegrees, 1, rotationDrag);
    drawLayerMap("Specular map", TextureSlot::Specular, material.specularTexture,
        "RGB x Specular color, A x Specular weight");
    drawLayerMap("Anisotropy map", TextureSlot::Anisotropy, material.anisotropyTexture,
        "RG direction, B x Anisotropy (path tracing)");

    DrawMetalPresets(material);

    ImGui::SeparatorText("Layers");
    drawLayerMap("Layers map", TextureSlot::Layers, material.layersTexture,
        "R x Coat weight, G x Coat roughness, B x Fuzz weight, A x Film thickness (path tracing)");

    if(ImGui::CollapsingHeader("Coat", material.coatWeight > 0.0f ? ImGuiTreeNodeFlags_DefaultOpen : 0))
    {
        ImGui::PushID("Coat");
        InspectorDragFloats("Weight", &material.coatWeight, 1, unitIntervalDrag);
        ColorInputControls::LinearColorEdit("Color", material.coatColor.data());
        InspectorDragFloats("Roughness", &material.coatRoughness, 1, unitIntervalDrag);

        if(InspectorDragFloats("IOR", &material.coatIor, 1, iorDrag) != InspectorDragResult::Idle)
        {
            material.coatIor = (std::max)(material.coatIor, (std::numeric_limits<float>::min)());
        }

        InspectorDragFloats("Darkening", &material.coatDarkening, 1, unitIntervalDrag);
        int coatNormal = material.coatFollowsBaseNormal ? 1 : 0;

        if(ImGui::Combo("Coat normal", &coatNormal, "Smooth\0Same as base\0"))
        {
            material.coatFollowsBaseNormal = coatNormal == 1;
        }

        ImGui::Checkbox("Tint coat color by base texture", &material.coatTintByBaseTexture);
        ImGui::SetItemTooltip("Engine option: multiplies Color by the base color texture. Off is pure OpenPBR.");
        ImGui::PopID();
    }

    if(ImGui::CollapsingHeader("Fuzz", material.fuzzWeight > 0.0f ? ImGuiTreeNodeFlags_DefaultOpen : 0))
    {
        ImGui::PushID("Fuzz");
        InspectorDragFloats("Weight", &material.fuzzWeight, 1, unitIntervalDrag);
        ColorInputControls::LinearColorEdit("Color", material.fuzzColor.data());
        InspectorDragFloats("Roughness", &material.fuzzRoughness, 1, unitIntervalDrag);
        ImGui::Checkbox("Tint fuzz color by base texture", &material.fuzzTintByBaseTexture);
        ImGui::SetItemTooltip("Engine option: multiplies Color by the base color texture. Off is pure OpenPBR.");
        ImGui::PopID();
    }

    if(ImGui::CollapsingHeader("Thin film", material.thinFilmWeight > 0.0f ? ImGuiTreeNodeFlags_DefaultOpen : 0))
    {
        ImGui::PushID("ThinFilm");
        InspectorDragFloats("Weight", &material.thinFilmWeight, 1, unitIntervalDrag);
        constexpr InspectorDragSpec thicknessDrag{0.005f, 0.0f, 2.0f, false, "%.3f um"};

        if(InspectorDragFloats("Thickness", &material.thinFilmThickness, 1, thicknessDrag) != InspectorDragResult::Idle)
        {
            material.thinFilmThickness = (std::max)(material.thinFilmThickness, 0.0f);
        }

        if(InspectorDragFloats("IOR", &material.thinFilmIor, 1, iorDrag) != InspectorDragResult::Idle)
        {
            material.thinFilmIor = (std::max)(material.thinFilmIor, (std::numeric_limits<float>::min)());
        }

        ImGui::PopID();
    }

    ImGui::SeparatorText("Ambient occlusion");
    ImGui::TextDisabled("Legacy lighting always applies the AO map.");
    InspectorDragFloats("AO in path tracing: diffuse", &material.aoDiffuse, 1, unitIntervalDrag);
    InspectorDragFloats("AO in path tracing: specular", &material.aoSpecularWeight, 1, unitIntervalDrag);

    if(ImGui::IsItemHovered())
    {
        ImGui::SetTooltip("Path tracing computes occlusion itself. These let a baked AO map add small-scale occlusion "
            "the geometry lacks; 0 is OpenPBR's behaviour.");
    }

    DrawVertexColor(material);
    DrawDecalSurface(material);

    ImGui::SeparatorText("Opacity");
    int opacityMode = static_cast<int>(material.opacityMode);

    if(ImGui::Combo("Opacity mode", &opacityMode, "Opaque\0Masked\0Blend\0Additive (non-OpenPBR)\0"))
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
        "emission only, with no coverage (beams, glows). Blend and Additive draw in the forward pass. Mode, Two-sided and "
        "Solid for air apply to the scene when the material is saved.");

    const bool coverageOpacity = material.opacityMode == MaterialOpacityMode::Masked ||
        material.opacityMode == MaterialOpacityMode::Blend;

    if(coverageOpacity)
    {
        if(material.opacityMode == MaterialOpacityMode::Masked)
        {
            InspectorDragFloats("Opacity cutoff", &material.opacityCutoff, 1, unitIntervalDrag);
        }

        InspectorDragFloats("Geometry opacity", &material.geometryOpacity, 1, unitIntervalDrag);
        ImGui::SetItemTooltip("Multiplies the opacity texture (OpenPBR geometry_opacity).");
    }

    if(material.opacityMode == MaterialOpacityMode::Masked)
    {
        ImGui::Checkbox("Solid for air", &material.airSolid);
        ImGui::SetItemTooltip("Masked surfaces let AIR wind and mist through. Set this for surfaces that should block "
            "them (dense hedges, solid-looking panels).");
        int distantCutout = static_cast<int>(material.distantCutout);

        if(ImGui::Combo("Distant cutout", &distantCutout, "Dithered\0Dithered late\0Fixed\0"))
        {
            material.distantCutout = static_cast<MaterialDistantCutout>(distantCutout);
        }

        ImGui::SetItemTooltip("The alpha test far away, with DLSS. Dithered: once many texels share a pixel the cutoff "
            "turns to noise DLSS blends, so thin strands (chain-link fences) keep their density. Dithered late: the same, "
            "from further away. Fixed: the cutoff at every distance (foliage: small leaves stay solid instead of grainy).");
    }

    if(IsThinTranslucent(material))
    {
        // A sheet light passes through is seen and lit from both sides, so the renderer always draws both faces.
        bool alwaysTwoSided = true;
        ImGui::BeginDisabled();
        ImGui::Checkbox("Two-sided (required by thin-walled translucency)", &alwaysTwoSided);
        ImGui::EndDisabled();
    }
    else
    {
        ImGui::Checkbox("Two-sided", &material.twoSided);
        ImGui::SetItemTooltip("Draws back faces too (single-plane leaves, fences, cloth).");
    }

    if(ImGui::CollapsingHeader("Transmission", material.transmissionWeight > 0.0f ? ImGuiTreeNodeFlags_DefaultOpen : 0))
    {
        ImGui::PushID("Transmission");
        InspectorDragFloats("Weight", &material.transmissionWeight, 1, unitIntervalDrag);
        ImGui::SetItemTooltip("OpenPBR transmission_weight: glass. Any transmission draws the material in the forward "
            "pass. The IOR and roughness are Specular's.");
        ColorInputControls::LinearColorEdit("Color", material.transmissionColor.data());
        constexpr InspectorDragSpec depthDrag{0.1f, 0.0f, 1000.0f, false, "%.2f cm"};

        if(InspectorDragFloats("Depth", &material.transmissionDepth, 1, depthDrag) != InspectorDragResult::Idle)
        {
            material.transmissionDepth = (std::max)(material.transmissionDepth, 0.0f);
        }

        ImGui::SetItemTooltip("OpenPBR transmission_depth: the distance at which the transmitted light takes the color. "
            "0 makes the color a constant tint.");

        // Thin-walled is a Geometry setting (OpenPBR geometry_thin_walled), shown with Subsurface above.
        if(!material.thinWalled)
        {
            int refractionModel = static_cast<int>(material.refractionModel);

            if(ImGui::Combo("Thickness model", &refractionModel, "Box\0Sphere\0"))
            {
                material.refractionModel = static_cast<MaterialRefractionModel>(refractionModel);
            }

            ImGui::SetItemTooltip("How far light travels inside the object, for the refraction offset and the color: Box, a "
                "slab as thick as the object's smallest side; Sphere, a ball that wide.");
            ImGui::Checkbox("Screen refraction", &material.screenRefraction);
            ImGui::SetItemTooltip("Refract a copy of the screen behind the object. Off: blend over it (tint and absorption "
                "kept). In the path-traced modes the copy is taken before denoising, so refraction shows its noise.");
        }

        ImGui::Checkbox("Path-traced transmission", &material.pathTracedTransmission);
        ImGui::SetItemTooltip("With the project's Path-traced transparency on (Path Tracing and Reference), the path tracer "
            "traces this glass: real refraction, absorption and tinted shadows. Otherwise the forward layer draws it.");
        ImGui::PopID();
    }

    if(ImGui::CollapsingHeader("Emission", material.emissionLuminance > 0.0f ? ImGuiTreeNodeFlags_DefaultOpen : 0))
    {
        ImGui::PushID("Emission");
        constexpr InspectorDragSpec luminanceDrag{1.0f, 0.0f, 1.0e6f, false, "%.1f nits"};

        if(InspectorDragFloats("Luminance", &material.emissionLuminance, 1, luminanceDrag) != InspectorDragResult::Idle)
        {
            material.emissionLuminance = (std::max)(material.emissionLuminance, 0.0f);
        }

        ImGui::SetItemTooltip("OpenPBR emission_luminance in nits (cd/m2). The emission texture, when set, multiplies "
            "Color.");
        // CS10/CS10c: the emission color's input mode (sRGB, Display P3, Rec.2020, Wavelength) and purity. The emission
        // texture stays sRGB; these apply to the color factor.
        ColorInputControls::Options colorOptions;
        ColorInputControls::ModeCombo("Color input", material.emissionColor.data(), material.emissionInput, colorOptions);
        ColorInputControls::ColorWidget("Color", material.emissionColor.data(), material.emissionInput, colorOptions);
        ColorInputControls::PuritySlider("Purity", material.emissionInput);
        ImGui::PopID();
    }

    if(MaterialRendersForward(material.opacityMode, material.transmissionWeight))
    {
        ImGui::SeparatorText("Forward pass");
        int shadowMode = static_cast<int>(material.shadowMode);

        if(ImGui::Combo("Shadows", &shadowMode, "None\0Cutout\0"))
        {
            material.shadowMode = static_cast<MaterialShadowMode>(shadowMode);
        }

        ImGui::SetItemTooltip("Cutout: opacity at or above the cutoff casts a solid shadow.");
        ImGui::InputInt("Render order", &material.renderOrder);
        ImGui::SetItemTooltip("Sorts transparent objects at the same distance (higher draws later, on top).");
        int passOrder = static_cast<int>(material.passOrder);

        if(ImGui::Combo("Pass", &passOrder, "Default\0After upscaling\0"))
        {
            material.passOrder = static_cast<MaterialPassOrder>(passOrder);
        }

        ImGui::SetItemTooltip("After upscaling: drawn at output resolution after DLSS (thin lines, wires).");
    }

    // Engine extension (OpenPBR leaves texture mapping to the host): one UV transform for every texture of the material.
    ImGui::SeparatorText("Texture mapping (Engine)");
    constexpr InspectorDragSpec tilingDrag{0.01f};
    InspectorDragFloats("UV tiling", material.uvTiling.data(), 2, tilingDrag);
    ImGui::SetItemTooltip("How many times the textures repeat across the mesh's UV range (U, V). Applies to every texture "
        "of this material, in raster and path tracing; parallax relief keeps its height.");

    for(float& tiling : material.uvTiling)
    {
        // The serializer accepts positive tiling only (0 collapses every texel to one point; mirroring is not supported).
        if(!(tiling >= 0.001f))
        {
            tiling = 0.001f;
        }
    }

    InspectorDragFloats("UV offset", material.uvOffset.data(), 2, tilingDrag);
    ImGui::SetItemTooltip("Shifts the textures across the surface, in texture repeats (U, V).");

    ImGui::SeparatorText("Surface detail");

    if(ImGui::Combo("Mode", &detail, "NormalOnly\0ParallaxOcclusion\0GeometryWithParallaxFallback\0"))
    {
        const bool enteringParallax = material.surfaceDetailMode == SurfaceDetailMode::NormalOnly &&
            static_cast<SurfaceDetailMode>(detail) != SurfaceDetailMode::NormalOnly;
        material.surfaceDetailMode = static_cast<SurfaceDetailMode>(detail);

        // A coat over parallax relief defaults to following the base normal (the smooth normal reads as a flat sheet of
        // glass over the relief; POM report decision 4). The Layers section can set it back.
        if(enteringParallax)
        {
            material.coatFollowsBaseNormal = true;
        }
    }

    constexpr InspectorDragSpec heightDrag{0.001f};
    InspectorDragFloats("Height scale", &material.heightScale, 1, heightDrag);
    InspectorDragFloats("Height bias", &material.heightBias, 1, heightDrag);

    // The relief spans heightBias to heightBias + heightScale, 0 being the mesh surface. Only the part below the surface
    // gets a depth offset (SurfaceDetail.hlsli SurfaceDetailWorldOffset).
    const float reliefTop = (std::max)(material.heightBias, material.heightBias + material.heightScale);

    if(material.surfaceDetailMode != SurfaceDetailMode::NormalOnly && reliefTop > 0.0f)
    {
        ImGui::TextDisabled("Relief above the mesh surface gets no depth offset (contact, shadows and fog see the "
            "flat surface there).");
        ImGui::TextDisabled("Height bias = -Height scale puts the whole relief below the surface.");
    }

    if(material.surfaceDetailMode != SurfaceDetailMode::NormalOnly)
    {
        ImGui::Checkbox("Clip silhouettes", &material.parallaxSilhouette);
        ImGui::SetItemTooltip("The relief cuts the mesh's outline where the surface ends or turns sharply (box edges, "
            "the border of a plane). Turn off for meshes laid side by side, whose shared borders would show gaps.");
        int wallTexture = static_cast<int>(material.wallTexture);

        if(ImGui::Combo("Wall texture", &wallTexture, "Off (stretched)\0Raised side\0Lower side\0Split\0"))
        {
            material.wallTexture = static_cast<MaterialWallTexture>(wallTexture);
        }

        ImGui::SetItemTooltip("Where the texture on steep relief walls comes from, instead of the edge smeared down the "
            "wall. Raised side: the raised surface's texture continues over its edge (bricks, tiles, grates, carved "
            "grooves). Lower side: the lower surface's texture rises up the wall (thin raised details such as rivets, "
            "welds, wires or embossed text). Split: the top half from the raised side, the bottom half from the lower side.");
    }

    if(material.surfaceDetailMode == SurfaceDetailMode::GeometryWithParallaxFallback)
    {
        DrawDisplacementGeometry(material);
    }

    // Height maps stored at 8 bits step visibly once the relief is deep (256 levels over the height scale).
    constexpr float EightBitHeightLimit = 0.05f;

    if(material.surfaceDetailMode != SurfaceDetailMode::NormalOnly && material.heightTexture &&
       std::abs(material.heightScale) > EightBitHeightLimit)
    {
        const HeightPrecision precision = QueryHeightPrecision(*material.heightTexture, paths, registry);

        if(precision.known && !precision.sixteenBit)
        {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "8-bit height over 5 cm: the relief shows %.1f mm steps.",
                std::abs(material.heightScale) * 1000.0f / 255.0f);

            if(precision.sixteenBitSource)
            {
                if(ImGui::Button("Use 16-bit height"))
                {
                    SwitchHeightTo16Bit(precision.path, paths, registry);
                }

                ImGui::SetItemTooltip("Saves the height texture's import as R16 (2 bytes per texel) and refreshes the "
                    "materials using it.");
            }
            else
            {
                ImGui::TextDisabled("The height image is 8-bit: export it as a 16-bit PNG for finer steps.");
            }
        }
    }

    ImGui::Checkbox("Prefer ARM", &material.preferARM);

    ImGui::SeparatorText("Texture references");
    ImGui::PushID(rootID.c_str());
    ImGui::PushID(m_record->id.ToString().c_str());
    ImGui::PushID(static_cast<int>(m_texturePickerGeneration));

    DrawTextureReference("Base color", TextureSlot::BaseColor, material.baseColorTexture, paths, registry, selectionValid);
    DrawTextureReference("Normal", TextureSlot::Normal, material.normalTexture, paths, registry, selectionValid);
    DrawTextureReference("Roughness", TextureSlot::Roughness, material.roughnessTexture, paths, registry, selectionValid);
    DrawTextureReference("Metallic", TextureSlot::Metallic, material.metallicTexture, paths, registry, selectionValid);
    DrawTextureReference("ARM", TextureSlot::ARM, material.armTexture, paths, registry, selectionValid);
    DrawTextureReference("AO", TextureSlot::AO, material.aoTexture, paths, registry, selectionValid);
    DrawTextureReference("Height", TextureSlot::Height, material.heightTexture, paths, registry, selectionValid);
    DrawTextureReference("Emission", TextureSlot::Emission, material.emissionTexture, paths, registry, selectionValid);
    DrawTextureReference("Subsurface", TextureSlot::Subsurface, material.subsurfaceTexture, paths, registry,
        selectionValid);
    DrawTextureReference("Opacity", TextureSlot::Opacity, material.opacityTexture, paths, registry, selectionValid);

    if(coverageOpacity && !material.opacityTexture)
    {
        ImGui::TextDisabled(material.baseColorTexture ? "None: opacity comes from the base color texture's alpha." :
            "None, and no base color texture: opacity is Geometry opacity alone.");
    }

    ImGui::PopID();
    ImGui::PopID();
    ImGui::PopID();
}

// Whether texture rows may edit the draft: never through a popup whose project or material registry identity changed.
bool InspectorPanel::TextureSelectionValid(const ProjectPaths& paths, const ProjectAssetRegistry& registry) const
{
    const AssetRecord* current = m_record ? registry.Find(m_record->id) : nullptr;
    return current && current->type == AssetType::Material && current->relativePath == m_record->relativePath &&
        paths.GetRoot() == m_projectRoot;
}

void InspectorPanel::DrawVertexColor(MaterialAssetData& material)
{
    ImGui::SeparatorText("Vertex color");
    ImGui::PushID("VertexColor");
    ImGui::Checkbox("Tint base color by vertex color", &material.vertexColorTint);
    ImGui::SetItemTooltip("Engine option: multiplies the base color by the mesh's vertex color RGB. A mesh without vertex "
        "colors is white.");

    constexpr const char* channels[] = {"Red", "Green", "Blue", "Alpha"};

    for(size_t channel = 0; channel < std::size(channels); ++channel)
    {
        ImGui::PushID(static_cast<int>(channel));
        int route = static_cast<int>(material.vertexColorRoutes[channel]);

        if(ImGui::Combo(channels[channel], &route,
            "None AO Roughness Coat weight Fuzz weight Specular weight Blend mask (reserved) Accumulation (R grime, G soot, B dust, A wet) "))
        {
            material.vertexColorRoutes[channel] = static_cast<MaterialVertexColorRoute>(route);
        }

        ImGui::SetItemTooltip("The value this channel multiplies: white keeps it, black removes it. AO reaches path tracing "
            "through the AO settings above. Coat, fuzz and specular show in path tracing. A route scales a layer the material "
            "has; it cannot add one.");

        if(material.vertexColorRoutes[channel] != MaterialVertexColorRoute::None || material.vertexColorInverts[channel])
        {
            ImGui::Indent();
            ImGui::Checkbox("Invert", &material.vertexColorInverts[channel]);
            ImGui::SetItemTooltip("Uses 1 - channel, so an unpainted (white) mesh reads 0: for example, dry until painted.");
            ImGui::Unindent();
        }

        ImGui::PopID();
    }

    ImGui::PopID();
}

// Decal design DC3/DC7: the material's decal groups, porosity and accumulation, each automatic until the material sets its own.
void InspectorPanel::DrawDecalSurface(MaterialAssetData& material)
{
    ImGui::SeparatorText("Decals & surface (Engine)");
    ImGui::PushID("DecalSurface");

    const float transmissionWeight = material.transmissionWeight;
    const std::uint8_t automaticGroups = MaterialAutomaticDecalGroups(material.opacityMode, transmissionWeight,
        material.twoSided);
    bool automatic = !material.decalGroups.has_value();

    if(ImGui::Checkbox("Automatic decal groups", &automatic))
    {
        material.decalGroups = automatic ? std::optional<std::uint8_t>{} : std::optional<std::uint8_t>{automaticGroups};
    }

    ImGui::SetItemTooltip("Automatic: transparent materials are Glass, masked two-sided materials (leaves, grass) are Foliage, "
        "and every other material is in every group except Glass and Foliage. A decal applies where its receiver groups "
        "and the material's share a group.");

    std::uint8_t groups = material.decalGroups ? *material.decalGroups : automaticGroups;
    ImGui::BeginDisabled(automatic);

    for(unsigned int group = 0; group < MaterialDecalGroup::Count; ++group)
    {
        bool member = (groups & (1u << group)) != 0u;

        if(group % 4u != 0u)
        {
            ImGui::SameLine();
        }

        if(ImGui::Checkbox(MaterialDecalGroup::Names[group], &member))
        {
            groups = static_cast<std::uint8_t>(member ? groups | (1u << group) : groups & ~(1u << group));
            material.decalGroups = groups;
        }
    }

    ImGui::EndDisabled();

    bool automaticPorosity = !material.porosity.has_value();

    if(ImGui::Checkbox("Automatic porosity", &automaticPorosity))
    {
        material.porosity = automaticPorosity ? std::optional<float>{} :
            std::optional<float>{MaterialAutomaticPorosity(material.metallic)};
    }

    float porosity = material.porosity ? *material.porosity : MaterialAutomaticPorosity(material.metallic);
    ImGui::BeginDisabled(automaticPorosity);

    if(SliderInput::SliderFloat("Porosity", &porosity, 0.0f, 1.0f, "%.2f"))
    {
        material.porosity = porosity;
    }

    ImGui::EndDisabled();
    ImGui::SetItemTooltip("How much the surface darkens when wet (concrete about 0.8, wood 0.6, plastic 0.1, metal 0). "
        "Automatic: 0.5 for dielectrics, falling to 0 with metalness. Stored now; wetness arrives with decal phase P4.");

    bool accepts = material.acceptsAccumulation ? *material.acceptsAccumulation :
        (material.decalGroups ? *material.decalGroups : automaticGroups) != MaterialDecalGroup::Foliage;

    if(ImGui::Checkbox("Accepts accumulation", &accepts))
    {
        material.acceptsAccumulation = accepts;
    }

    ImGui::SetItemTooltip("Whether grime, soot, dust and wetness may collect on the surface (on unless the material is only "
        "Foliage). Stored now; accumulation arrives with decal phase P4.");

    if(material.acceptsAccumulation && ImGui::SmallButton("Automatic##accumulation"))
    {
        material.acceptsAccumulation.reset();
    }

    ImGui::PopID();
}

void InspectorPanel::DrawSubsurface(MaterialAssetData& material)
{
    constexpr InspectorDragSpec unitIntervalDrag{0.005f, 0.0f, 1.0f, true, "%.4f"};
    constexpr InspectorDragSpec anisotropyDrag{0.005f, -1.0f, 1.0f, true, "%.3f"};

    // OpenPBR geometry_thin_walled: shared by glass (no refraction offset) and subsurface (thin translucent sheet).
    ImGui::SeparatorText("Geometry");
    ImGui::Checkbox("Thin-walled", &material.thinWalled);
    ImGui::SetItemTooltip("OpenPBR geometry_thin_walled: a sheet with no inside. Glass: windows, shopfronts, bottles "
        "modelled as one shell, with no refraction offset. Subsurface: leaves, paper, fabric and awnings that light "
        "shines through.");

    ImGui::SeparatorText("Subsurface");
    ImGui::PushID("Subsurface");

    if(ImGui::BeginCombo("Preset", "Choose..."))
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

    InspectorDragFloats("Weight", &material.subsurfaceWeight, 1, unitIntervalDrag);
    ImGui::SetItemTooltip("OpenPBR subsurface_weight. Thin-walled: the share of the diffuse base that scatters through "
        "the sheet. Not thin-walled: blends the diffuse color toward Color (volumetric subsurface is future work).");
    ColorInputControls::LinearColorEdit("Color", material.subsurfaceColor.data());
    InspectorDragFloats("Anisotropy", &material.subsurfaceAnisotropy, 1, anisotropyDrag);
    ImGui::SetItemTooltip("Share sent through the surface: -1 all reflected, 0 half, +1 all transmitted.");
    ImGui::Checkbox("Tint by base color texture", &material.subsurfaceTintByBaseTexture);
    ImGui::SetItemTooltip("Engine option: multiplies Color by the base color texture (leaf veins, printed paper). Off "
        "is pure OpenPBR.");

    ImGui::BeginDisabled();
    float radius = material.subsurfaceRadius;
    std::array<float, 3> radiusScale = material.subsurfaceRadiusScale;
    ImGui::DragFloat("Radius", &radius);
    ImGui::DragFloat3("Radius scale", radiusScale.data());
    ImGui::EndDisabled();
    ImGui::TextDisabled("Radius is used when Thin-walled is off; volumetric subsurface is future work.");

    if(material.subsurfaceWeight > 0.0f && material.transmissionWeight > 0.0f)
    {
        ImGui::TextDisabled("Ignored: the material has transmission (glass).");
    }

    ImGui::PopID();
}

void InspectorPanel::DrawMetalPresets(MaterialAssetData& material)
{
    // The presets and the complex-IOR helper fill base_color and specular_color with F82-tint colors and make the base
    // fully metallic. They are conveniences: nothing about the choice is stored.
    if(ImGui::BeginCombo("Metal preset", "Choose..."))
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

void InspectorPanel::DrawTextureReference(
    const char* label,
    TextureSlot slot,
    std::optional<std::string>& reference,
    const ProjectPaths& paths,
    const ProjectAssetRegistry& registry,
    bool selectionValid)
{
    ImGui::PushID(label);
    ImGui::TextUnformatted(label);
    std::string display = "None";
    std::string description;
    bool missing = false;

    if(reference)
    {
        const auto id = AssetID::ParseReference(*reference);
        const AssetRecord* record = id ? registry.Find(*id) : nullptr;
        missing = true;

        if(record && record->type == AssetType::Texture)
        {
            display = record->relativePath.filename().string();
            description = record->relativePath.generic_string();
            const auto availability = ResolveAvailability(paths, registry, record->id);
            missing = availability != AssetAvailability::Available;

            description += "\n";
            description += TextureAvailabilityReason(*record, availability);

            if(missing)
            {
                display = "Missing / unavailable: " + display;
            }
        }
        else
        {
            display = id ? "Missing / invalid texture reference" : "Invalid texture reference";
            description += !id ? "Invalid texture reference." :
                record ? "\nRegistry type mismatch: expected Texture." : "\nAsset is not registered.";
        }
    }

    const float buttonWidth = ImGui::GetFrameHeight();
    const float fieldWidth = (std::max)(1.0f, ImGui::GetContentRegionAvail().x -
        buttonWidth - ImGui::GetStyle().ItemSpacing.x);
    ImGui::SetNextItemWidth(fieldWidth);

    if(missing)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.65f, 0.3f, 1.0f));
    }

    ImGui::InputText("##Reference", display.data(), display.size() + 1, ImGuiInputTextFlags_ReadOnly);

    if(missing)
    {
        ImGui::PopStyleColor();
    }

    if(ImGui::IsItemHovered() && !description.empty())
    {
        ImGui::SetTooltip("%s", description.c_str());
    }

    ImGui::SameLine();

    if(!selectionValid)
    {
        ImGui::BeginDisabled();
    }

    if(ImGui::Button("...", ImVec2(buttonWidth, 0.0f)))
    {
        DismissTexturePicker();
        m_texturePicker = TexturePickerIdentity{*m_record, m_projectRoot, slot, m_texturePickerGeneration};
        m_textureSearch.fill(0);
        m_refreshTextureChoices = true;
        ImGui::OpenPopup("TexturePicker");
    }

    if(!selectionValid)
    {
        ImGui::EndDisabled();
    }

    ImGui::SetNextWindowSize(ImVec2(360.0f, 480.0f), ImGuiCond_Appearing);

    if(ImGui::BeginPopup("TexturePicker"))
    {
        m_texturePickerDrawn = true;

        if(!selectionValid || !TexturePickerMatches(slot, paths, registry) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        {
            ImGui::CloseCurrentPopup();
            DismissTexturePicker();
        }
        else
        {
            DrawTexturePickerContents(slot, paths, registry);
        }

        ImGui::EndPopup();
    }

    if(m_texturePicker && m_texturePicker->slot == slot && !ImGui::IsPopupOpen("TexturePicker"))
    {
        DismissTexturePicker();
    }

    ImGui::PopID();
}

void InspectorPanel::DismissTexturePicker()
{
    m_texturePickerFolder.clear();
    PruneTexturePickerRequests(true);
    m_texturePicker.reset();
    m_texturePickerError.clear();

    // Opening the picker always starts from a fresh scan.
    m_texturePickerListing.reset();
}

void InspectorPanel::PruneTexturePickerRequests(bool all)
{
    for(auto request = m_texturePickerRequests.begin(); request != m_texturePickerRequests.end();)
    {
        if(!all && request->second.visible)
        {
            ++request;
            continue;
        }

        if(m_thumbnailRenderer && request->second.ticket)
        {
            m_thumbnailRenderer->GetTextureThumbnailCache().Release(request->second.ticket,
                TextureThumbnailCache::Consumer::MaterialInspector);
        }

        request = m_texturePickerRequests.erase(request);
    }
}

bool InspectorPanel::TexturePickerMatches(TextureSlot slot, const ProjectPaths& paths,
    const ProjectAssetRegistry& registry) const
{
    if(!m_texturePicker || !m_record || !m_material || m_texturePicker->slot != slot ||
        m_texturePicker->generation != m_texturePickerGeneration ||
        m_texturePicker->project != paths.GetRoot() || m_projectRoot != paths.GetRoot())
    {
        return false;
    }

    const auto& opened = m_texturePicker->material;
    const auto* current = registry.Find(opened.id);
    return m_record->id == opened.id && m_record->relativePath == opened.relativePath &&
        current && current->type == AssetType::Material && current->relativePath == opened.relativePath;
}

std::optional<std::string>* InspectorPanel::GetTextureSlot(TextureSlot slot)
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

bool InspectorPanel::ApplyTextureSelection(const AssetRecord* texture, const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    if(!m_texturePicker || !TexturePickerMatches(m_texturePicker->slot, paths, registry) ||
        ProjectAssetResolver::Resolve(paths, registry, m_texturePicker->material.id).status !=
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
        const auto* current = registry.Find(texture->id);

        if(!current || current->type != AssetType::Texture || current->relativePath != texture->relativePath ||
            ProjectAssetResolver::Resolve(paths, registry, texture->id).status != AssetAvailability::Available)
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

    // Draw's existing change detection schedules validation and the 400 ms autosave.
    ImGui::CloseCurrentPopup();
    DismissTexturePicker();
    return true;
}

void InspectorPanel::RefreshTextureChoices(const ProjectAssetRegistry& registry)
{
    const auto textures = registry.GetAssets(AssetType::Texture);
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

    PruneTexturePickerRequests(true);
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

AssetAvailability InspectorPanel::ResolveAvailability(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    const AssetID& id)
{
    if(m_assetAvailability)
    {
        return m_assetAvailability->Find(paths, registry, id);
    }

    return ProjectAssetResolver::Resolve(paths, registry, id).status;
}

namespace
{
    std::string TextureFilenameLabel(const std::string& filename, float width)
    {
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

        return label + "...";
    }
}

bool InspectorPanel::DrawTextureTile(const AssetRecord& texture, float extent, bool selected,
    const ProjectPaths& paths, const ProjectAssetRegistry& registry)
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
        const TextureThumbnailCache::Preview* image = nullptr;

        if(m_thumbnailRenderer)
        {
            auto& cache = m_thumbnailRenderer->GetTextureThumbnailCache();
            const auto ticket = cache.Request(paths, registry, texture,
                TextureThumbnailCache::Consumer::MaterialInspector);
            auto& request = m_texturePickerRequests[identity];

            if(request.ticket && request.ticket != ticket)
            {
                cache.Release(request.ticket, TextureThumbnailCache::Consumer::MaterialInspector);
            }

            request.ticket = ticket;
            request.visible = true;
            image = cache.Query(ticket);

            if(image && !image->invalidated && image->error.empty() && image->texture.GetResource())
            {
                const float scale = (extent - 6.0f) / static_cast<float>((std::max)(image->width, image->height));
                const ImVec2 size(image->width * scale, image->height * scale);
                const ImVec2 position(start.x + (extent - size.x) * 0.5f, start.y + (extent - size.y) * 0.5f);
                draw->AddImage(static_cast<ImTextureID>(cache.GetHandle(*image).ptr), position,
                    ImVec2(position.x + size.x, position.y + size.y));
            }
            else
            {
                error = image ? image->error : std::string{};
                image = nullptr;
            }
        }

        if(!image)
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

    const auto label = TextureFilenameLabel(filename, extent);
    ImGui::TextUnformatted(label.c_str());

    if(hovered || ImGui::IsItemHovered())
    {
        const auto path = texture.relativePath.generic_string();
        ImGui::SetTooltip("%s%s%s", path.c_str(), error.empty() ? "" : "\n", error.c_str());
    }

    ImGui::PopID();
    return pressed;
}

const InspectorPanel::TexturePickerListing& InspectorPanel::GetTexturePickerListing(const ProjectPaths& paths)
{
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

        if(!ProjectAssetRegistry::PathsEqual((paths.GetRoot() / texture.relativePath).lexically_normal().parent_path(), shownFolder))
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

void InspectorPanel::DrawTextureGrid(TextureSlot slot, const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    // The scan is drawn as it was taken; the Textures root and the folder's checks run again on every rescan.
    const TexturePickerListing& listing = GetTexturePickerListing(paths);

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
        const auto label = m_icons ? "##Folder" + child.string() : "[Folder] " + child.string();
        if(ImGui::Selectable(label.c_str(), false, ImGuiSelectableFlags_DontClosePopups))
        {
            m_texturePickerFolder /= child;
            return;
        }
        if(m_icons)
        {
            auto* draw = ImGui::GetWindowDrawList();
            m_icons->Draw(*draw, EditorIcon::Folder, position, ImVec2(iconSize, iconSize),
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

    std::string search(m_textureSearch.data());
    const auto lowercase = [](unsigned char character) { return static_cast<char>(std::tolower(character)); };
    std::transform(search.begin(), search.end(), search.begin(), lowercase);
    size_t matches = 0;

    // A chosen texture dismisses the picker, which discards the listing; the loop ends right after it.
    for(const std::size_t index : listing.textures)
    {
        const auto& texture = m_textureChoices[index];
        auto filtered = texture.relativePath.filename().string();
        std::transform(filtered.begin(), filtered.end(), filtered.begin(), lowercase);

        if(filtered.find(search) == std::string::npos)
        {
            continue;
        }

        ++matches;
        ImGui::TableNextColumn();
        const float extent = (std::max)(32.0f, (std::min)(120.0f, ImGui::GetContentRegionAvail().x));
        const bool selected = *reference && **reference == texture.id.ToReference();

        if(DrawTextureTile(texture, extent, selected, paths, registry) &&
            ApplyTextureSelection(&texture, paths, registry))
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

void InspectorPanel::DrawTexturePickerContents(TextureSlot slot,
    const ProjectPaths& paths, const ProjectAssetRegistry& registry)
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
        if(m_thumbnailRenderer)
        {
            auto& cache = m_thumbnailRenderer->GetTextureThumbnailCache();

            for(const auto& texture : registry.GetAssets(AssetType::Texture))
            {
                cache.Invalidate((paths.GetRoot() / texture.relativePath).lexically_normal());
            }
        }

        ++m_previewTextureRefresh;
        m_refreshTextureChoices = true;
        m_texturePickerError.clear();
    }

    ImGui::SameLine();
    const auto* reference = GetTextureSlot(slot);

    if(ImGui::Selectable("None", reference && !*reference, ImGuiSelectableFlags_DontClosePopups, ImVec2(80.0f, 0.0f)) &&
        ApplyTextureSelection(nullptr, paths, registry))
    {
        return;
    }

    if(!m_texturePickerError.empty())
    {
        ImGui::TextWrapped("%s", m_texturePickerError.c_str());
    }

    RefreshTextureChoices(registry);

    for(auto& [identity, request] : m_texturePickerRequests)
    {
        request.visible = false;
    }

    ImGui::Separator();

    if(ImGui::BeginChild("TextureList", ImVec2(0.0f, 0.0f)))
    {
        DrawTextureGrid(slot, paths, registry);
    }

    ImGui::EndChild();
    PruneTexturePickerRequests();
}

bool InspectorPanel::HasUnsavedChanges() const
{
    if(m_acousticMaterial)
    {
        return m_savedAcousticMaterial && !(*m_acousticMaterial == *m_savedAcousticMaterial);
    }

    return m_material && m_savedMaterial && !EqualMaterials(*m_material, *m_savedMaterial);
}

bool InspectorPanel::TakeRefreshRequest()
{
    return std::exchange(m_refreshRequested, false);
}

void InspectorPanel::Revert()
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

std::optional<std::filesystem::path> InspectorPanel::TakeSavedMaterialSource()
{
    return std::exchange(m_savedThumbnailSource, std::nullopt);
}

bool InspectorPanel::Save(
    const ProjectPaths& paths,
    const ProjectAssetRegistry& registry,
    bool overwriteConflict)
{
    m_saveScheduled = false;

    if(m_acousticMaterial)
    {
        return SaveAcousticMaterial(paths, registry, overwriteConflict);
    }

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

bool InspectorPanel::WriteMaterial(
    const ProjectPaths& paths,
    const ProjectAssetRegistry& registry,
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
        m_status = "Material saved. Runtime materials are unchanged.";
        return true;
    }
    catch(const std::exception& error)
    {
        m_status = error.what();
        return false;
    }
}

InspectorPanel::LeaveDecision InspectorPanel::DrawUnsavedConfirmation(
    const ProjectPaths& paths,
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

std::vector<MaterialSavedRevision> InspectorPanel::TakeSavedMaterialRevisions()
{
    return std::exchange(m_savedMaterialRevisions, {});
}

void InspectorPanel::EndWorkingMaterial()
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

void InspectorPanel::ResetWorkingMaterialNotifications()
{
    m_workingMaterialRevisions.clear();
    m_lastWorkingDraft.reset();
    m_lastWorkingBaseline.reset();
    m_workingWasActive = false;
}

std::vector<MaterialWorkingRevision> InspectorPanel::TakeWorkingMaterialRevisions(bool active)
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

void InspectorPanel::DrawDisplacementGeometry(MaterialAssetData& material)
{
    using Geometry = MaterialDisplacementGeometry;
    Geometry& geometry = material.displacementGeometry;
    ImGui::SeparatorText("Geometry");
    ImGui::Checkbox("Force POM", &geometry.forceParallax);
    ImGui::SetItemTooltip("Renders with parallax occlusion mapping only: no displaced geometry, also in ray tracing.");
    ImGui::BeginDisabled(geometry.forceParallax);

    constexpr InspectorDragSpec scaleDrag{0.01f, Geometry::MinimumScale, Geometry::MaximumScale, true, "%.2fx"};
    constexpr InspectorDragSpec morphDrag{0.01f, Geometry::MinimumMorphSmoothness, Geometry::MaximumMorphSmoothness, true,
        "%.2f"};
    const auto clampScale = [](float& value, float minimum, float maximum)
    {
        value = std::isfinite(value) ? std::clamp(value, minimum, maximum) : 1.0f;
    };

    if(InspectorDragFloats("Detail", &geometry.detail, 1, scaleDrag) != InspectorDragResult::Idle)
    {
        clampScale(geometry.detail, Geometry::MinimumScale, Geometry::MaximumScale);
    }

    ImGui::SetItemTooltip("Smaller triangles near the camera: 2x halves their edges (never below 3 pixels; the project's "
        "displacement quality sets the base size).");

    if(InspectorDragFloats("Geometry range", &geometry.geometryRange, 1, scaleDrag) != InspectorDragResult::Idle)
    {
        clampScale(geometry.geometryRange, Geometry::MinimumScale, Geometry::MaximumScale);
    }

    ImGui::SetItemTooltip("How far displaced geometry reaches before parallax mapping takes over: 2x reaches twice as far.");

    if(InspectorDragFloats("RT detail", &geometry.rayDetail, 1, scaleDrag) != InspectorDragResult::Idle)
    {
        clampScale(geometry.rayDetail, Geometry::MinimumScale, Geometry::MaximumScale);
    }

    ImGui::SetItemTooltip("The density of the mesh that rays trace (shadows, reflections, path tracing): 2x halves its "
        "3 cm edges. Capped at 256k triangles per mesh and by the project's ray tracing budget.");

    if(InspectorDragFloats("Morph smoothness", &geometry.morphSmoothness, 1, morphDrag) != InspectorDragResult::Idle)
    {
        clampScale(geometry.morphSmoothness, Geometry::MinimumMorphSmoothness, Geometry::MaximumMorphSmoothness);
    }

    ImGui::SetItemTooltip("How gradually new detail grows in as the camera approaches: 2 spreads it over four times the "
        "distance (softer, slightly more triangles in motion).");
    ImGui::Checkbox("Fade at UV seams", &geometry.seamFade);
    ImGui::SetItemTooltip("Flattens the relief to the mesh surface along UV seams, for height maps that do not match "
        "across them. Off: both sides take the higher height, so seams never crack.");
    ImGui::Checkbox("Fade at open edges", &geometry.openEdgeFade);
    ImGui::SetItemTooltip("Flattens the relief to the mesh surface along the mesh's open edges, so it meets what lies "
        "beside the mesh. Off for meshes whose borders should keep their relief.");
    ImGui::EndDisabled();
}
