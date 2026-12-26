#include "Editor/Editor.h"
#include "Editor/InspectorLayout.h"
#include "Editor/UVTransformControls.h"
#include "Editor/InspectorNumericDrag.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "assets/ProjectAssetRegistry.h"

#include <imgui.h>

#include <algorithm>
#include <cstdio>

// UV tiling per mesh and object (decisions U2/U3, Josh 2026-12-24): the Inspector's UV Tiling section. Every mesh object shows
// its material slots' Tiling and Offset: the object's own value (with a reset arrow back to the mesh default) or the inherited
// one. Engine primitives also get "UVs follow object size" and the texture size. One history entry per finished edit; the
// object's SurfaceUVComponent is removed again when everything is back at its default.
namespace
{
    bool IsDefault(const SurfaceUVComponent& component)
    {
        return component == SurfaceUVComponent{};
    }

    std::string Describe(const UVTransform& transform)
    {
        char text[96];
        std::snprintf(text, sizeof(text), "%g x %g", transform.tiling[0], transform.tiling[1]);
        std::string result = text;

        if(transform.offset != std::array<float, 2>{0.0f, 0.0f})
        {
            std::snprintf(text, sizeof(text), ", offset %g, %g", transform.offset[0], transform.offset[1]);
            result += text;
        }

        return result;
    }
}

bool Editor::CommitObjectSurfaceUV(IDemoScene& scene, const SceneObjectMetadata& selection,
    const std::optional<SurfaceUVComponent>& before, const std::optional<SurfaceUVComponent>& after)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession || !RenameSessionMatches(scene, *m_historySession) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation())
    {
        m_surfaceUVEditStatus = "UV tiling can be edited in a stopped scene without pending edits.";
        return false;
    }

    if(before == after)
    {
        return true;
    }

    try
    {
        auto command = MakeComponentChange({{selection.objectID, before, after}});
        const size_t bytes = ComponentChangePayloadBytes(*command);
        SceneHistoryEntry entry{std::move(command), m_historyEpoch, bytes};
        m_sceneHistory.reserve(kSceneHistoryCapacity);
        const FileSceneRuntime::ComponentEditRequest request{&selection, selection.objectID, before, after};

        if(!owner->EditObjectComponents({&request, 1}, &m_surfaceUVEditStatus))
        {
            return false;
        }

        AppendSceneHistoryEntry(std::move(entry));
        m_surfaceUVEditStatus.clear();
        return true;
    }
    catch(const std::exception& exception)
    {
        m_surfaceUVEditStatus = exception.what();
        return false;
    }
}

void Editor::DrawObjectSurfaceUVControls(IDemoScene& scene, const ProjectAssetRegistry& registry,
    const SceneObjectInspectorView& view)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    SceneObjectMetadata selection;
    SceneObjectDocument object;

    if(!owner || view.materialSlots.empty() || !InspectSelection(*owner, selection, object) || object.meshReference.empty())
    {
        return;
    }

    const auto meshID = AssetID::ParseReference(object.meshReference);
    const AssetRecord* mesh = meshID ? registry.Find(*meshID) : nullptr;
    const std::vector<MeshSlotUVTransform> noDefaults;
    const std::vector<MeshSlotUVTransform>& meshDefaults = mesh && mesh->type == AssetType::Mesh ? mesh->defaultUVTransforms :
        noDefaults;
    const PrimitiveUVShape primitive = mesh && mesh->type == AssetType::Mesh ?
        SurfaceUV::PrimitiveShapeForPath(mesh->relativePath.generic_string()) : PrimitiveUVShape::None;

    const bool blocked = !ResolveComponentEditTarget(scene, selection);
    const std::optional<SurfaceUVComponent> current = object.surfaceUV;
    SurfaceUVComponent edited = current.value_or(SurfaceUVComponent{});
    bool commit = false;

    ImGui::PushID("SurfaceUV");
    ImGui::PushID(selection.objectID.c_str());
    ImGui::Separator();
    InspectorLayout::TextUnformatted("UV Tiling");
    ImGui::SetItemTooltip("How large the materials' textures are on this object. Materials no longer carry tiling: the mesh "
        "sets a default per slot (Mesh tab) and each object can override it here.");
    ImGui::BeginDisabled(blocked);
    const float labelWidth = (std::max)(70.0f, ImGui::GetContentRegionAvail().x * 0.36f);

    if(primitive != PrimitiveUVShape::None)
    {
        if(InspectorLayout::Checkbox("UVs follow object size", &edited.followObjectSize))
        {
            commit = true;
        }

        ImGui::SetItemTooltip("On: the texture keeps its real size however the %s is scaled (a 20 m floor box repeats a 1 m "
            "texture 20 times). Off: one texture stretches across each face, as before.",
            primitive == PrimitiveUVShape::Cube ? "cube" : "sphere");

        if(edited.followObjectSize)
        {
            const std::string key = selection.objectID + "|size";

            if(m_surfaceUVDraftKey != key)
            {
                m_surfaceUVTextureSizeDraft = edited.textureSize;
            }

            ImGui::AlignTextToFramePadding();
            InspectorLayout::TextUnformatted("Texture size");
            ImGui::SameLine(labelWidth);
            ImGui::SetNextItemWidth(-1.0f);
            const InspectorDragSpec sizeDrag{0.01f, SurfaceUVComponent::MinimumTextureSize, 1000.0f, false, "%.4g m"};
            const InspectorDragResult drag = InspectorDragFloats("##TextureSize", &m_surfaceUVTextureSizeDraft, 1, sizeDrag);
            ImGui::SetItemTooltip("The size in metres one repeat of the texture covers.");

            if(drag == InspectorDragResult::Editing)
            {
                m_surfaceUVDraftKey = key;
            }
            else if(drag == InspectorDragResult::Committed || drag == InspectorDragResult::Cancelled)
            {
                m_surfaceUVDraftKey.clear();

                if(drag == InspectorDragResult::Committed)
                {
                    edited.textureSize = std::clamp(m_surfaceUVTextureSizeDraft, SurfaceUVComponent::MinimumTextureSize,
                        SurfaceUVComponent::MaximumTextureSize);
                    commit = edited.textureSize != current.value_or(SurfaceUVComponent{}).textureSize;
                }
            }
        }
    }

    for(const auto& slot : view.materialSlots)
    {
        ImGui::PushID(slot.id.c_str());
        const UVTransform* meshDefault = SurfaceUV::FindSlot(meshDefaults, slot.id);
        const UVTransform* own = SurfaceUV::FindSlot(edited.slots, slot.id);
        const bool hasOwn = own != nullptr;
        const std::string key = selection.objectID + "|" + slot.id;
        const UVTransform shownValue = hasOwn ? *own : meshDefault ? *meshDefault : UVTransform{};

        if(m_surfaceUVDraftKey != key)
        {
            m_surfaceUVDraft = shownValue;
        }

        if(view.materialSlots.size() > 1)
        {
            InspectorLayout::TextDisabled("%s", slot.name.empty() ? slot.id.c_str() : slot.name.c_str());
        }

        const std::string inherited = meshDefault ? "the mesh default (" + Describe(*meshDefault) + ")" :
            std::string("no tiling (1 x 1)");
        const auto result = DrawUVTransformControls("Slot", m_surfaceUVDraft, hasOwn, inherited.c_str(), labelWidth);

        if(!hasOwn)
        {
            InspectorLayout::TextDisabled(meshDefault ? "Mesh default" : "Inherited");
        }

        if(result == UVTransformControlResult::Editing)
        {
            m_surfaceUVDraftKey = key;
        }
        else if(result == UVTransformControlResult::Committed)
        {
            m_surfaceUVDraftKey.clear();

            if(m_surfaceUVDraft != shownValue)
            {
                SurfaceUV::SetSlot(edited.slots, slot.id, m_surfaceUVDraft);
                commit = true;
            }
        }
        else if(result == UVTransformControlResult::Reset)
        {
            m_surfaceUVDraftKey.clear();
            SurfaceUV::EraseSlot(edited.slots, slot.id);
            commit = true;
        }

        ImGui::PopID();
    }

    ImGui::EndDisabled();
    ImGui::PopID();
    ImGui::PopID();

    if(commit && !blocked)
    {
        const std::optional<SurfaceUVComponent> after = IsDefault(edited) ? std::nullopt :
            std::optional<SurfaceUVComponent>(edited);
        CommitObjectSurfaceUV(scene, selection, current, after);
    }

    if(!m_surfaceUVEditStatus.empty())
    {
        InspectorLayout::TextLine("%s", m_surfaceUVEditStatus.c_str());
    }
}
