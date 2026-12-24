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
}

const std::optional<MaterialPreviewRequest>& InspectorPanel::GetPreviewRequest()
{
    static const std::optional<MaterialPreviewRequest> none;
    const bool loaded = m_materialSession && m_materialSession->IsLoaded();
    return m_previewViewport.Compose(loaded ? m_materialSession->GetPreviewRequest() : none);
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
    if(rectangle.size.x <= 0.0f || rectangle.size.y <= 0.0f)
    {
        DismissTexturePicker();
        return;
    }

    const bool materialLayout = m_materialSession && m_materialSession->IsLoaded();

    ImGui::SetNextWindowPos(rectangle.position, ImGuiCond_Always);
    ImGui::SetNextWindowSize(rectangle.size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing;

    if(materialLayout)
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
        const ImVec2 available = ImGui::GetContentRegionAvail();
        const float spacing = ImGui::GetStyle().ItemSpacing.y;
        const float labelHeight = ImGui::GetTextLineHeightWithSpacing();
        const float previewSize = (std::max)(0.0f, (std::min)(available.x,
            available.y * 0.45f - labelHeight - spacing * 2.0f));

        if(materialLayout)
        {
            // AE4: the shared material session draws its Details panel (header, search, categories) above the preview.
            const float propertiesHeight = (std::max)(1.0f,
                available.y - previewSize - labelHeight - spacing * 2.0f - 1.0f);
            ImGui::BeginChild("Material Properties", ImVec2(0.0f, propertiesHeight));
            m_materialSession->Draw(paths, registry, protectedAction);
        }
        else
        {
            if(ImGui::Button("Refresh"))
            {
                m_refreshRequested = true;
            }

            if(m_record)
            {
                const auto name = m_record->relativePath.stem().string();
                const auto path = m_record->relativePath.generic_string();
                ImGui::TextWrapped("%s: %s", m_record->type == AssetType::AcousticMaterial ? "Acoustic Material" :
                    "Material", name.c_str());
                ImGui::TextWrapped("Path: %s", path.c_str());
            }

            if(m_acousticMaterial)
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
        }

        if(materialLayout)
        {
            ImGui::EndChild();
            ImGui::Separator();
            ImGui::TextUnformatted("Material Preview");
            GetPreviewRequest();
            const ImVec2 remaining = ImGui::GetContentRegionAvail();
            const float size = (std::max)(0.0f, (std::min)(previewSize,
                (std::min)(remaining.x, remaining.y)));

            if(size > 0.0f)
            {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (remaining.x - size) * 0.5f);
                m_previewViewport.Draw(size, preview);
            }
        }
    }

    ImGui::End();
    ImGui::PopStyleVar(2);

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
    m_materialSession.reset();
    m_projectRoot = paths.GetRoot();
    m_externalConflict = false;
    m_showConflictConfirmation = false;
    m_saveScheduled = false;
    m_leaveFlushAttempted = false;

    m_persistenceState = PersistenceState::Saved;
    m_record.reset();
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

    // AE4: an asset tab already editing this material lends its session, so both show ONE working copy.
    m_materialSession = m_materialSessionProvider ? m_materialSessionProvider(*m_record) : nullptr;

    if(!m_materialSession)
    {
        m_materialSession = std::make_shared<MaterialDetailsPanel>();
    }

    if(!m_materialSession->IsLoaded() && !m_materialSession->Load(*m_record, paths, registry))
    {
        m_status = m_materialSession->GetStatus();
        m_materialSession.reset();
        return;
    }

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

void InspectorPanel::DismissTexturePicker()
{
    if(m_materialSession)
    {
        m_materialSession->DismissTexturePicker();
    }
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

bool InspectorPanel::HasUnsavedChanges() const
{
    if(m_acousticMaterial)
    {
        return m_savedAcousticMaterial && !(*m_acousticMaterial == *m_savedAcousticMaterial);
    }

    // A material also open in an asset tab stays edited there: moving the Inspector on loses nothing.
    return m_materialSession && m_materialSession->HasUnsavedChanges() && !m_materialSession->IsOpenInTab();
}

bool InspectorPanel::TakeRefreshRequest()
{
    return std::exchange(m_refreshRequested, false);
}

void InspectorPanel::Revert()
{
    if(m_acousticMaterial && m_savedAcousticMaterial)
    {
        m_acousticMaterial = m_savedAcousticMaterial;
    }

    m_status.clear();
    m_externalConflict = false;
    m_showConflictConfirmation = false;
    m_saveScheduled = false;
    m_persistenceState = PersistenceState::Saved;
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

    m_persistenceState = PersistenceState::Saved;
    return true;
}

InspectorPanel::LeaveDecision InspectorPanel::DrawUnsavedConfirmation(
    const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    if(!m_acousticMaterial && m_materialSession)
    {
        if(!HasUnsavedChanges())
        {
            return LeaveDecision::Proceed;
        }

        switch(m_materialSession->DrawUnsavedConfirmation(paths, registry))
        {
        case MaterialDetailsPanel::LeaveDecision::Proceed: return LeaveDecision::Proceed;
        case MaterialDetailsPanel::LeaveDecision::Cancel: return LeaveDecision::Cancel;
        default: return LeaveDecision::Pending;
        }
    }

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

