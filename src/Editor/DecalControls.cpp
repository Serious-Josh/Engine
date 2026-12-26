#include "Editor/Editor.h"
#include "Editor/InspectorLayout.h"
#include "Editor/SliderInput.h"

#include "Core/Log.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Editor/AssetPicker.h"
#include "Editor/ColorInputControls.h"
#include "Editor/ViewportLineClip.h"
#include "Editor/ViewportPicking.h"
#include "Project/ProjectPaths.h"
#include "Renderer/MaterialTypes.h"
#include "Scene/FileSceneRuntime.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectAssetResolver.h"

#include "imgui.h"
#include "ImGuizmo.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <span>
#include <unordered_map>

// Decal phase P0 (build/decals/Decal_System_Design.md §10): the Decal Inspector, its material's values, the placement tool and
// the decal boxes in the viewport.

namespace
{
    // A new decal's box: 1 x 1 m across the surface, 0.25 m deep (half in front of it, half behind).
    const Vector3 PlacedDecalScale{1.0f, 1.0f, 0.25f};

    std::string Lowercase(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char character)
        {
            return static_cast<char>(std::tolower(character));
        });
        return text;
    }

    // The Euler angles (the Transform convention, Rz * Ry * Rx) of the rotation whose columns are the given orthonormal axes.
    Vector3 EulerFromAxes(const Vector3& axisX, const Vector3& axisY, const Vector3& axisZ)
    {
        const float sinePitch = std::clamp(-axisX.z, -1.0f, 1.0f);
        Vector3 rotation;
        rotation.y = std::asin(sinePitch);

        if(std::abs(sinePitch) < 0.9999f)
        {
            rotation.x = std::atan2(axisY.z, axisZ.z);
            rotation.z = std::atan2(axisX.y, axisX.x);
        }
        else
        {
            // Gimbal lock: the roll folds into the yaw.
            rotation.x = 0.0f;
            rotation.z = std::atan2(-axisY.x, axisY.y);
        }

        return rotation;
    }

    // A decal on the surface at `point` with normal `normal`: local +Z along the normal (it projects along -Z, into the surface),
    // local +Y upright on walls and away from the camera on floors and ceilings.
    Transform DecalTransformAt(const Vector3& point, const Vector3& normal, const Vector3& cameraForward, float turn = 0.0f,
        float scale = 1.0f)
    {
        const Vector3 axisZ = normal.Normalized();
        const Vector3 reference = std::abs(axisZ.y) < 0.95f ? Vector3{0.0f, 1.0f, 0.0f} : cameraForward;
        Vector3 axisY = reference - axisZ * Vector3::Dot(axisZ, reference);

        if(axisY.Length() < 1e-4f)
        {
            axisY = std::abs(axisZ.x) < 0.9f ? Vector3{1.0f, 0.0f, 0.0f} : Vector3{0.0f, 0.0f, 1.0f};
            axisY = axisY - axisZ * Vector3::Dot(axisZ, axisY);
        }

        axisY = axisY.Normalized();
        Vector3 axisX = Vector3::Cross(axisY, axisZ);

        // Phase P4 scatter: a turn (radians) about the normal.
        if(turn != 0.0f)
        {
            const Vector3 turnedX = axisX * std::cos(turn) + axisY * std::sin(turn);
            axisY = axisY * std::cos(turn) - axisX * std::sin(turn);
            axisX = turnedX;
        }

        Transform transform;
        transform.position = point;
        transform.rotation = EulerFromAxes(axisX, axisY, axisZ);
        transform.scale = Vector3{PlacedDecalScale.x * scale, PlacedDecalScale.y * scale, PlacedDecalScale.z};
        return transform;
    }

    // Brush fixes (2026-12-23): picking trees per mesh geometry, built the first time a ray reaches a mesh's bounds. An entry is
    // keyed by the geometry and checked against its storage, so geometry that was replaced or reloaded builds a new tree.
    struct PickingTreeEntry
    {
        const void* vertices = nullptr;
        const void* indices = nullptr;
        std::size_t vertexCount = 0;
        std::size_t indexCount = 0;
        ViewportPicking::PickingTree tree;
    };

    const ViewportPicking::PickingTree& PickingTreeFor(const ImportedMesh& geometry, bool indexed,
        std::span<const MeshSubmesh> ranges)
    {
        // Trees of geometry no longer in the scene are dropped together once there are many.
        constexpr std::size_t EntryLimit = 4096;
        static std::unordered_map<const ImportedMesh*, PickingTreeEntry> entries;
        auto found = entries.find(&geometry);

        if(found != entries.end() && found->second.vertices == geometry.vertices.data() &&
            found->second.indices == geometry.indices.data() && found->second.vertexCount == geometry.vertices.size() &&
            found->second.indexCount == geometry.indices.size())
        {
            return found->second.tree;
        }

        if(found == entries.end() && entries.size() >= EntryLimit)
        {
            entries.clear();
        }

        PickingTreeEntry& entry = entries[&geometry];
        entry.vertices = geometry.vertices.data();
        entry.indices = geometry.indices.data();
        entry.vertexCount = geometry.vertices.size();
        entry.indexCount = geometry.indices.size();
        entry.tree = ViewportPicking::BuildPickingTree(geometry, indexed, ranges);
        return entry.tree;
    }

    // The nearest authored surface under the ray, with its face normal turned towards the ray (and its object's slot).
    bool RaycastSurface(const IDemoScene& demoScene, const ViewportPicking::Ray& ray, Vector3& point, Vector3& normal,
        std::size_t* hitSlot = nullptr, const std::size_t* onlySlot = nullptr)
    {
        const Scene& scene = demoScene.GetScene();
        const auto& slots = scene.GetSlots();
        double nearest = ray.maxDistance;
        bool hit = false;

        for(size_t index = 0; index < slots.size(); ++index)
        {
            if(scene.IsRuntimeSlot(index) || (onlySlot && index != *onlySlot))
            {
                continue;
            }

            const auto& object = slots[index];
            const auto* mesh = object.GetMesh();
            const ImportedMesh* geometry = mesh ? demoScene.GetMeshGeometry(*mesh) : nullptr;

            if(!geometry || mesh->GetVertexCount() != geometry->vertices.size() || mesh->GetIndexCount() != geometry->indices.size())
            {
                continue;
            }

            const Matrix4& model = object.GetPresentationTransform().currentModel;
            const auto ranges = std::span<const MeshSubmesh>(mesh->GetMetadata().submeshes);

            // The world bounds first (cheap), so only meshes the ray reaches get a tree; then the mesh's picking tree.
            if(!ViewportPicking::RayReachesBounds(ray, model, mesh->GetBounds(), nearest))
            {
                continue;
            }

            if(ViewportPicking::IntersectMeshTree(ray, model, mesh->GetBounds(), *geometry, mesh->IsIndexed(), ranges,
                PickingTreeFor(*geometry, mesh->IsIndexed(), ranges), nearest, &normal))
            {
                hit = true;

                if(hitSlot)
                {
                    *hitSlot = index;
                }
            }
        }

        if(!hit)
        {
            return false;
        }

        if(Vector3::Dot(normal, ray.direction) > 0.0f)
        {
            normal = normal * -1.0f;
        }

        point = ray.origin + ray.direction * static_cast<float>(nearest);
        return true;
    }

    // Decal phase P2: the object a decal placed on `slot` should follow: the object itself when it has a moving (Dynamic or
    // Kinematic) physics body, else none.
    Ecs::EntityRef MovingBodyAt(const FileSceneRuntime* runtime, std::size_t slot)
    {
        if(!runtime)
        {
            return {};
        }

        const Ecs::Entity entity = runtime->GetSlotEntity(static_cast<RenderObjectID>(slot));
        const std::optional<SceneObjectDocument> object =
            entity != Ecs::NullEntity ? runtime->ExtractAuthoredObject(entity) : std::nullopt;

        if(!object || !object->physics || object->physics->bodyType == Physics::BodyType::Static)
        {
            return {};
        }

        return Ecs::EntityRef{std::string(), object->id};
    }

    // A world point through the view-projection, in viewport pixels; nothing behind the camera.
    std::optional<ImVec2> ProjectPoint(const Matrix4& viewProjection, const Vector3& point, ImVec2 origin, ImVec2 size)
    {
        float clip[4];

        for(int row = 0; row < 4; ++row)
        {
            clip[row] = viewProjection.m[row][0] * point.x + viewProjection.m[row][1] * point.y + viewProjection.m[row][2] * point.z +
                viewProjection.m[row][3];
        }

        if(clip[3] <= 1e-4f)
        {
            return std::nullopt;
        }

        return ImVec2(origin.x + (clip[0] / clip[3] * 0.5f + 0.5f) * size.x, origin.y + (0.5f - clip[1] / clip[3] * 0.5f) * size.y);
    }

    Vector3 TransformPoint(const Matrix4& model, float x, float y, float z)
    {
        return Vector3{model.m[0][0] * x + model.m[0][1] * y + model.m[0][2] * z + model.m[0][3],
            model.m[1][0] * x + model.m[1][1] * y + model.m[1][2] * z + model.m[1][3],
            model.m[2][0] * x + model.m[2][1] * y + model.m[2][2] * z + model.m[2][3]};
    }

    // The unit box's twelve edges, an arrow along its projection (-Z) and the name over its top edge.
    void DrawDecalBox(ImDrawList& draw, const Matrix4& viewProjection, const Matrix4& model, ImVec2 origin, ImVec2 size, ImU32 color,
        const char* name)
    {
        const ViewportLineClip::ScreenPoint screenOrigin{origin.x, origin.y};
        const ViewportLineClip::ScreenPoint screenSize{size.x, size.y};
        const auto line = [&](const Vector3& start, const Vector3& end, float thickness)
        {
            if(const auto segment = ViewportLineClip::Project(viewProjection, start, end, screenOrigin, screenSize))
            {
                draw.AddLine(ImVec2(segment->start[0], segment->start[1]), ImVec2(segment->end[0], segment->end[1]), color, thickness);
            }
        };
        std::array<Vector3, 8> corners;

        for(std::size_t index = 0; index < corners.size(); ++index)
        {
            corners[index] = TransformPoint(model, (index & 1) ? 0.5f : -0.5f, (index & 2) ? 0.5f : -0.5f, (index & 4) ? 0.5f : -0.5f);
        }

        for(std::size_t index = 0; index < corners.size(); ++index)
        {
            for(const std::size_t bit : {std::size_t{1}, std::size_t{2}, std::size_t{4}})
            {
                if((index & bit) == 0)
                {
                    line(corners[index], corners[index | bit], 1.5f);
                }
            }
        }

        // The projection arrow: from the box's front face through its centre to the back face, with a head.
        const Vector3 front = TransformPoint(model, 0.0f, 0.0f, 0.5f);
        const Vector3 back = TransformPoint(model, 0.0f, 0.0f, -0.5f);
        line(front, back, 2.0f);
        line(back, TransformPoint(model, 0.12f, 0.0f, -0.3f), 2.0f);
        line(back, TransformPoint(model, -0.12f, 0.0f, -0.3f), 2.0f);

        if(name && *name)
        {
            if(const auto label = ProjectPoint(viewProjection, TransformPoint(model, 0.0f, 0.5f, 0.0f), origin, size))
            {
                draw.AddText(ImVec2(label->x + 4.0f, label->y - ImGui::GetFontSize() - 2.0f), color, name);
            }
        }
    }

    // A combo of the project's assets of one type (and None); true when the choice changed. Assets in any folder (D5): the
    // dropdown is the shared flat picker (search, folder, narrow-to-folder; Missing assets listed greyed), one per combo.
    bool AssetCombo(const char* label, const ProjectAssetRegistry& registry, AssetType type, std::optional<std::string>& reference)
    {
        static std::unordered_map<ImGuiID, AssetPicker> pickers;
        std::string current = "None";
        const auto id = reference ? AssetID::ParseReference(*reference) : std::nullopt;
        const AssetRecord* record = id ? registry.Find(*id) : nullptr;

        if(record && record->type == type)
        {
            current = (record->missing ? "Missing: " : "") + record->relativePath.stem().string();
        }
        else if(reference)
        {
            current = "Unavailable reference";
        }

        bool changed = false;
        AssetPicker& picker = pickers[ImGui::GetID(label)];
        ImGui::SetNextWindowSizeConstraints(ImVec2(360.0f, 0.0f), ImVec2(FLT_MAX, FLT_MAX));

        if(InspectorLayout::BeginCombo(label, current.c_str(), ImGuiComboFlags_HeightLargest))
        {
            if(ImGui::IsWindowAppearing())
            {
                picker.Reset();
            }

            if(ImGui::Selectable("None", !reference))
            {
                changed = reference.has_value();
                reference.reset();
            }

            AssetPicker::Options options;
            options.type = type;
            options.current = reference.value_or(std::string());
            options.listHeight = 300.0f;

            if(const auto picked = picker.Draw("Assets", registry, options))
            {
                const std::string pickedReference = picked->id.ToReference();
                changed = !reference || *reference != pickedReference;
                reference = pickedReference;
                ImGui::CloseCurrentPopup();
            }

            ImGui::EndCombo();
        }

        if(record && ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("%s%s", record->missing ? "Missing: " : "", record->relativePath.generic_string().c_str());
        }

        return changed;
    }
}

bool Editor::CommitObjectDecal(IDemoScene& scene, const SceneObjectMetadata& selection, const std::optional<DecalComponent>& before,
    const std::optional<DecalComponent>& after)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession || !RenameSessionMatches(scene, *m_historySession) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation())
    {
        m_decalEditStatus = "Decal authoring requires a stopped scene without pending edits.";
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
        // Reserve before mutation; appending the accepted command is noexcept.
        m_sceneHistory.reserve(kSceneHistoryCapacity);

        if(!owner->SetObjectDecal(selection, before, after, &m_decalEditStatus))
        {
            return false;
        }

        AppendSceneHistoryEntry(std::move(entry));
        m_decalEditStatus.clear();
        return true;
    }
    catch(const std::exception& exception)
    {
        m_decalEditStatus = exception.what();
        return false;
    }
}

void Editor::DrawObjectDecalControls(IDemoScene& scene, const ProjectPaths& projectPaths, const ProjectAssetRegistry& registry)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    SceneObjectMetadata selection;
    SceneObjectDocument object;

    if(!owner || !InspectSelection(*owner, selection, object) || !object.decal)
    {
        m_decalDraft.reset();
        return;
    }

    if(m_decalDraftObject != selection.objectID)
    {
        m_decalDraft.reset();
        m_decalDraftObject = selection.objectID;
        m_decalEditStatus.clear();
    }

    const bool blocked = !ResolveComponentEditTarget(scene, selection);
    const DecalComponent& current = *object.decal;
    DecalComponent edited = m_decalDraft.value_or(current);
    bool changed = false;
    bool finished = false;
    const auto add = [&](bool itemChanged)
    {
        changed |= itemChanged;
        finished |= ImGui::IsItemDeactivatedAfterEdit();
    };
    const auto addInstant = [&](bool itemChanged)
    {
        changed |= itemChanged;
        finished |= itemChanged;
    };

    ImGui::PushID("Decal");
    ImGui::PushID(selection.objectID.c_str());
    ImGui::Separator();
    InspectorLayout::TextUnformatted("Decal");
    ImGui::SameLine();
    ImGui::BeginDisabled(blocked);
    const bool remove = InspectorLayout::SmallButton("Remove");

    // Stage 1: the material.
    std::optional<std::string> material = edited.material.empty() ? std::nullopt : std::optional<std::string>(edited.material);

    if(AssetCombo("Material", registry, AssetType::DecalMaterial, material))
    {
        edited.material = material.value_or(std::string());
        addInstant(true);
    }

    ImGui::SameLine();

    if(InspectorLayout::SmallButton("New") && !m_decalMaterialCreationRequest)
    {
        // A new material in Decals/, named after the first free "Decal N", assigned to this decal once created.
        std::error_code error;

        for(int attempt = 1; attempt < 1000; ++attempt)
        {
            const std::filesystem::path relative = std::filesystem::path("Decals") / ("Decal " + std::to_string(attempt) + ".decalmaterial");

            if(!std::filesystem::exists(projectPaths.GetRoot() / relative, error) && !error)
            {
                m_decalMaterialCreationRequest = DecalMaterialCreationRequest{relative, DecalMaterialData{}, selection.objectID};
                break;
            }
        }
    }

    ImGui::SetItemTooltip("A new decal material in Decals/, assigned to this decal.");

    // Stage 2: the projection.
    add(InspectorLayout::DragInt("Priority", &edited.priority, 0.2f));
    ImGui::SetItemTooltip("Where decals overlap, the higher priority lands on top.");
    add(SliderInput::SliderFloat("Opacity", &edited.opacity, 0.0f, 1.0f, "%.2f"));
    add(InspectorLayout::DragFloatRange2("Angle fade (deg)", &edited.angleFadeStartDegrees, &edited.angleFadeEndDegrees, 0.25f, 0.0f,
        DecalComponent::MaximumAngleDegrees, "%.1f", "%.1f", ImGuiSliderFlags_AlwaysClamp));
    ImGui::SetItemTooltip("Surfaces turned away from the projection by more than the first angle fade out, gone by the second.");
    add(SliderInput::SliderFloat("Depth fade", &edited.depthFade, 0.0f, 0.5f, "%.2f"));
    ImGui::SetItemTooltip("The share of the box's depth over which the decal fades out at its front and back.");

    if(InspectorLayout::TreeNode("Receivers"))
    {
        for(unsigned int group = 0; group < MaterialDecalGroup::Count; ++group)
        {
            bool receives = (edited.receiverMask >> group) & 1u;

            if(InspectorLayout::Checkbox(MaterialDecalGroup::Names[group], &receives))
            {
                edited.receiverMask = receives ? (edited.receiverMask | (1u << group)) : (edited.receiverMask & ~(1u << group));
                addInstant(true);
            }

            if(group % 4 != 3)
            {
                ImGui::SameLine();
            }
        }

        ImGui::TreePop();
    }

    ImGui::SetItemTooltip("The material decal groups this decal lands on (the material's \"Decals & surface\" groups).");

    // Phase P2: the object the decal follows (set when it is placed on a moving physics body).
    if(edited.parent.id.empty())
    {
        InspectorLayout::TextDisabled("Follows: nothing (stays where it is placed)");
    }
    else
    {
        const std::string parentName = owner && owner->m_runtime ? owner->m_runtime->GetAuthoredName(edited.parent.id) : std::string();
        InspectorLayout::Text("Follows: %s", parentName.empty() ? edited.parent.id.c_str() : parentName.c_str());
        ImGui::SameLine();

        if(InspectorLayout::SmallButton("Detach"))
        {
            edited.parent = {};
            addInstant(true);
        }

        ImGui::SetItemTooltip("Stop following the object: the decal stays at its placed position.");
    }

    // Stage 3: tools.
    if(InspectorLayout::Button(m_decalPlacement.armed ? "Placing... (Esc)" : "Place copies"))
    {
        if(m_decalPlacement.armed)
        {
            m_decalPlacement = DecalPlacementState{};
        }
        else
        {
            ArmDecalPlacement(edited);
        }
    }

    ImGui::SetItemTooltip("Each click on a surface places a new decal with these settings (Scatter: a drag places several).");
    ImGui::SameLine();
    InspectorLayout::Checkbox("Scatter", &m_decalScatter.enabled);
    ImGui::SetItemTooltip("Dragging places decals around the cursor, turned and sized at random.");
    InspectorLayout::Checkbox("Show bounds", &m_showDecalBounds);
    ImGui::SetItemTooltip("Draw every decal's box, not only the selected one's.");

    if(m_decalScatter.enabled)
    {
        SliderInput::SliderInt("Per dab", &m_decalScatter.count, 1, 16);
        SliderInput::SliderFloat("Scatter radius (m)", &m_decalScatter.radius, 0.1f, 8.0f, "%.2f");
        SliderInput::SliderFloat("Spacing (m)", &m_decalScatter.spacing, 0.1f, 8.0f, "%.2f");
        SliderInput::SliderFloat("Turn jitter", &m_decalScatter.rotationJitterDegrees, 0.0f, 180.0f, "%.0f deg");
        SliderInput::SliderFloat("Size jitter", &m_decalScatter.scaleJitter, 0.0f, 0.9f, "%.2f");

        if(!m_decalPlacement.queued.empty())
        {
            InspectorLayout::Text("Placing %zu more...", m_decalPlacement.queued.size());
        }
    }
    ImGui::EndDisabled();

    // Stage 4: crowding. A 1 m cell draws at most 32 decals; warn from 24 so there is room before any are dropped.
    if(m_decalCellStatistics.droppedEntries > 0)
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%u decal entries are not drawn: their 1 m cells already hold 32.",
            m_decalCellStatistics.droppedEntries);
    }
    else if(m_decalCellStatistics.crowdedCells > 0)
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%u cells hold 24 or more decals (32 at most draw per 1 m cell).",
            m_decalCellStatistics.crowdedCells);
    }

    if(m_decalCellStatistics.refusedCells > 0)
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "The decal cell table is full: %u cells were refused.",
            m_decalCellStatistics.refusedCells);
    }

    // A placed Accumulation decal that follows nothing is static grime: paint it into the accumulation volume instead (the
    // rule: the world is brush paint; movers get vertex paint or an attached decal; runtime grime comes from particles and
    // scripts). Attached decals keep the decal.
    const DecalMaterialDraft& materialDraft = m_decalMaterialDraft;
    const bool staticAccumulation = !edited.material.empty() && edited.parent.id.empty() &&
        materialDraft.reference == edited.material && !materialDraft.path.empty() &&
        materialDraft.shown.blendMode == DecalBlendMode::Accumulation;

    if(staticAccumulation)
    {
        InspectorLayout::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Static grime: paint it instead.");
        ImGui::SetItemTooltip("This Accumulation decal follows nothing, so it never moves. Grime painted with Accumulation Paint\n"
            "(Tools > Accumulation Paint) costs nothing per decal and blends into the surface; keep Accumulation decals for\n"
            "objects that move (attached) and for runtime grime.");
        ImGui::SameLine();

        if(InspectorLayout::SmallButton("Open Accumulation Paint"))
        {
            m_accumulationBrush.windowOpen = true;
        }
    }

    if(!edited.material.empty())
    {
        DrawDecalMaterialEditor(scene, projectPaths, registry, edited.material);
    }

    ImGui::PopID();
    ImGui::PopID();

    if(!blocked)
    {
        if(remove)
        {
            m_decalDraft.reset();
            CommitObjectDecal(scene, selection, current, std::nullopt);
        }
        else if(finished)
        {
            m_decalDraft.reset();
            CommitObjectDecal(scene, selection, current, edited);
        }
        else if(changed)
        {
            m_decalDraft = edited;
        }
    }

    if(!m_decalEditStatus.empty())
    {
        InspectorLayout::TextLine("%s", m_decalEditStatus.c_str());
    }
}

// The decal material's values, saved to its file when an edit finishes. Not undoable (a file, like the Acoustic Material
// values); every decal using the material shows the change at once.
void Editor::DrawDecalMaterialEditor(IDemoScene& scene, const ProjectPaths& projectPaths, const ProjectAssetRegistry& registry,
    const std::string& reference)
{
    DecalMaterialDraft& draft = m_decalMaterialDraft;

    if(draft.reference != reference)
    {
        draft = DecalMaterialDraft{};
        draft.reference = reference;
        const auto id = AssetID::ParseReference(reference);
        const AssetResolution resolved = id ? ProjectAssetResolver::Resolve(projectPaths, registry, *id) : AssetResolution{};

        if(resolved.status != AssetAvailability::Available ||
            !DecalMaterials::LoadFromFile(resolved.resolvedPath, draft.saved, &draft.error))
        {
            draft.error = draft.error.empty() ? "The decal material file is unavailable." : draft.error;
        }
        else
        {
            draft.path = resolved.resolvedPath;
            draft.shown = draft.saved;
        }
    }

    if(!InspectorLayout::TreeNode("Decal material"))
    {
        return;
    }

    if(draft.path.empty())
    {
        InspectorLayout::TextLine("%s", draft.error.c_str());
        ImGui::TreePop();
        return;
    }

    DecalMaterialData& values = draft.shown;
    bool finished = false;
    const auto add = [&](bool itemChanged)
    {
        finished |= itemChanged && !ImGui::IsItemActive();
        finished |= ImGui::IsItemDeactivatedAfterEdit();
    };

    int blendMode = static_cast<int>(values.blendMode);
    const char* blendNames[] = {"Paint", "Multiply", "Normal only", "Emissive", "Accumulation"};

    if(InspectorLayout::Combo("Blend", &blendMode, blendNames, IM_ARRAYSIZE(blendNames)))
    {
        values.blendMode = static_cast<DecalBlendMode>(blendMode);
        finished = true;
    }

    ImGui::SetItemTooltip("Paint replaces what it covers; Multiply darkens it (grime, stains); Normal only changes only the\n"
        "surface's relief; Emissive only adds light; Accumulation adds grime, soot, dust and wetness (its amounts below).");
    {
        // Linear (DecalMaterials schema 2): the numbers are linear, the swatch and picker show them sRGB-encoded.
        finished |= ColorInputControls::LinearColorEdit("Color", values.color.data()).finished;
    }
    finished |= AssetCombo("Color (A coverage)", registry, AssetType::Texture, values.colorTexture);
    finished |= AssetCombo("Normal", registry, AssetType::Texture, values.normalTexture);
    finished |= AssetCombo("ARM (R AO, G rough, B metal)", registry, AssetType::Texture, values.maskTexture);
    add(SliderInput::SliderFloat("Normal strength", &values.normalStrength, 0.0f, 4.0f, "%.2f"));
    add(SliderInput::SliderFloat("Roughness", &values.roughness, 0.0f, 1.0f, "%.2f"));
    add(SliderInput::SliderFloat("Metalness", &values.metalness, 0.0f, 1.0f, "%.2f"));

    if(InspectorLayout::TreeNode("Channel opacity"))
    {
        add(SliderInput::SliderFloat("Color##opacity", &values.colorOpacity, 0.0f, 1.0f, "%.2f"));
        add(SliderInput::SliderFloat("Normal##opacity", &values.normalOpacity, 0.0f, 1.0f, "%.2f"));
        add(SliderInput::SliderFloat("Roughness##opacity", &values.roughnessOpacity, 0.0f, 1.0f, "%.2f"));
        add(SliderInput::SliderFloat("Metalness##opacity", &values.metalnessOpacity, 0.0f, 1.0f, "%.2f"));
        add(SliderInput::SliderFloat("AO##opacity", &values.aoOpacity, 0.0f, 1.0f, "%.2f"));
        add(SliderInput::SliderFloat("Emission##opacity", &values.emissionOpacity, 0.0f, 1.0f, "%.2f"));
        add(SliderInput::SliderFloat("Specular##opacity", &values.specularOpacity, 0.0f, 1.0f, "%.2f"));
        ImGui::TreePop();
    }

    if(InspectorLayout::TreeNode("Emission and specular"))
    {
        // CS10/CS10c: input mode and purity of the emission color.
        ColorInputControls::Options colorOptions;
        ColorInputControls::Result colorEdit = ColorInputControls::ModeCombo("Emission input", values.emissionColor.data(),
            values.emissionInput, colorOptions);
        colorEdit |= ColorInputControls::ColorWidget("Emission color", values.emissionColor.data(), values.emissionInput,
            colorOptions);
        colorEdit |= ColorInputControls::PuritySlider("Emission purity", values.emissionInput);
        finished |= colorEdit.finished || (colorEdit.changed && !ImGui::IsAnyItemActive());
        add(InspectorLayout::DragFloat("Emission (nits)", &values.emissionLuminance, 1.0f, 0.0f, 1.0e6f, "%.1f"));
        finished |= AssetCombo("Emission texture", registry, AssetType::Texture, values.emissionTexture);
        finished |= InspectorLayout::Checkbox("Casts light", &values.castsLight);
        ImGui::SetItemTooltip("Path Tracing: the decal also lights its surroundings directly, as an emissive mesh does (up to\n"
            "256 decal lights per frame, the brightest and nearest first). Off: its glow reaches them only through bounces.");
        add(SliderInput::SliderFloat("Specular", &values.specular, 0.0f, 1.0f, "%.2f"));
        ImGui::SetItemTooltip("Multiplies the surface's specular weight where the decal covers it (with Specular opacity):\n"
            "dust and soot dull what they cover.");
        ImGui::TreePop();
    }

    if(InspectorLayout::TreeNode("Height blending"))
    {
        finished |= InspectorLayout::Checkbox("Height blend", &values.heightBlend);
        ImGui::SetItemTooltip("Keeps the decal in the receiver's low areas (its own height map): grime in mortar lines, paint\n"
            "chipping off the peaks first. Receivers without a height map take the decal everywhere.");
        add(SliderInput::SliderFloat("Height threshold", &values.heightBlendThreshold, 0.0f, 1.0f, "%.2f"));
        add(SliderInput::SliderFloat("Height softness", &values.heightBlendSoftness, 0.0f, 1.0f, "%.2f"));
        ImGui::TreePop();
    }

    finished |= InspectorLayout::Checkbox("Save runtime decals", &values.saveRuntimeDecals);
    ImGui::SetItemTooltip("Decals of this material that scripts spawn during play (Decals::Spawn) are kept in saved games.\n"
        "Off: they last until they fade or their level unloads.");

    if(InspectorLayout::TreeNode("Accumulation amounts"))
    {
        add(SliderInput::SliderFloat("Grime", &values.grime, 0.0f, 1.0f, "%.2f"));
        add(SliderInput::SliderFloat("Soot", &values.soot, 0.0f, 1.0f, "%.2f"));
        add(SliderInput::SliderFloat("Dust", &values.dust, 0.0f, 1.0f, "%.2f"));
        add(SliderInput::SliderFloat("Wet", &values.wet, 0.0f, 2.0f, "%.2f"));
        ImGui::TreePop();
    }

    if(finished && values != draft.saved)
    {
        draft.error.clear();

        if(DecalMaterials::SaveToFile(values, draft.path, &draft.error))
        {
            draft.saved = values;

            if(auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene))
            {
                owner->InvalidateDecalMaterials();
            }
        }
    }

    if(!draft.error.empty())
    {
        InspectorLayout::TextLine("%s", draft.error.c_str());
    }

    ImGui::TreePop();
}

bool Editor::RaycastViewportSurface(const IDemoScene& scene, ImVec2 mouse, Vector3& point, Vector3& normal,
    std::size_t* hitSlot, const std::size_t* onlySlot) const
{
    const Camera& camera = scene.GetViewSettings().GetCamera();
    ViewportPicking::Ray ray;
    return ViewportPicking::BuildPickingRay(camera, mouse.x, mouse.y, m_viewportImage.size.x, m_viewportImage.size.y, ray) &&
        RaycastSurface(scene, ray, point, normal, hitSlot, onlySlot);
}

void Editor::ScatterDecalsAt(const IDemoScene& scene, const Vector3& point, const Vector3& normal, const Vector3& cameraForward)
{
    // A deterministic xorshift, so a scatter can be repeated from the same settings.
    const auto next = [this]()
    {
        std::uint32_t& state = m_decalScatter.random;
        state ^= state << 13u;
        state ^= state >> 17u;
        state ^= state << 5u;
        return static_cast<float>(state >> 8u) / 16777216.0f;
    };
    constexpr std::size_t QueueLimit = 256;
    const Vector3 reference = std::abs(normal.y) < 0.9f ? Vector3{0.0f, 1.0f, 0.0f} : Vector3{1.0f, 0.0f, 0.0f};
    const Vector3 tangent = Vector3::Cross(normal, reference).Normalized();
    const Vector3 bitangent = Vector3::Cross(normal, tangent);

    for(int index = 0; index < m_decalScatter.count && m_decalPlacement.queued.size() < QueueLimit; ++index)
    {
        // A uniform point in the disc, then the surface under it along the normal (it may be another object).
        const float angle = 2.0f * std::numbers::pi_v<float> * next();
        const float distance = m_decalScatter.radius * std::sqrt(next());
        const Vector3 offset = (tangent * std::cos(angle) + bitangent * std::sin(angle)) * distance;
        ViewportPicking::Ray ray;
        ray.origin = point + offset + normal * 0.5f;
        ray.direction = normal * -1.0f;
        ray.maxDistance = 1.0f;
        Vector3 hitPoint;
        Vector3 hitNormal;

        if(!RaycastSurface(scene, ray, hitPoint, hitNormal))
        {
            continue;
        }

        const float turn = (next() * 2.0f - 1.0f) * m_decalScatter.rotationJitterDegrees * std::numbers::pi_v<float> / 180.0f;
        const float scale = 1.0f + (next() * 2.0f - 1.0f) * m_decalScatter.scaleJitter;
        m_decalPlacement.queued.push_back(DecalTransformAt(hitPoint, hitNormal, cameraForward, turn, (std::max)(0.05f, scale)));
    }
}

void Editor::ArmDecalPlacement(const DecalComponent& decalTemplate)
{
    m_decalPlacement = DecalPlacementState{};
    m_decalPlacement.armed = true;
    m_decalPlacement.decalTemplate = decalTemplate;
    m_decalPlacement.decalTemplate.parent = {};
}

bool Editor::HandleDecalPlacementInput(IDemoScene& scene)
{
    DecalPlacementState& placement = m_decalPlacement;
    placement.preview.reset();
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!placement.armed || !owner || owner->IsArchiveActivation() || IsSceneEditingLocked())
    {
        placement.armed = placement.armed && owner && !owner->IsArchiveActivation() && !IsSceneEditingLocked();
        return false;
    }

    if(m_viewportFocused && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        placement = DecalPlacementState{};
        return true;
    }

    // Phase P4 scatter: the queued decals are created one per frame, each once the last one has gone through.
    if(!placement.queued.empty() && m_historySession && RenameSessionMatches(scene, *m_historySession) &&
        !HasBlockingObjectCreation() && !m_decalObjectCreationRequest && !m_sceneOperationPending)
    {
        m_decalObjectCreationRequest = DecalObjectCreationRequest{placement.queued.front(), placement.decalTemplate,
            owner->GetRuntimeIdentity(), m_historyEpoch};
        placement.queued.pop_front();
    }

    const ImGuiIO& io = ImGui::GetIO();
    const float width = m_viewportImage.size.x;
    const float height = m_viewportImage.size.y;
    const ImVec2 mouse(io.MousePos.x - m_viewportImage.position.x, io.MousePos.y - m_viewportImage.position.y);
    const bool inside = width > 0.0f && height > 0.0f && mouse.x >= 0.0f && mouse.y >= 0.0f && mouse.x < width && mouse.y < height;
    const bool busy = !m_viewportHovered || m_sceneOperationPending || m_cameraLooking || m_panLeftHeld ||
        ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle) ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) || ImGuizmo::IsUsing();

    if(!inside || busy)
    {
        return false;
    }

    const Camera& camera = scene.GetViewSettings().GetCamera();
    ViewportPicking::Ray ray;
    Vector3 point;
    Vector3 normal;
    std::size_t hitSlot = 0;

    if(!ViewportPicking::BuildPickingRay(camera, mouse.x, mouse.y, width, height, ray) ||
        !RaycastSurface(scene, ray, point, normal, &hitSlot))
    {
        // No surface under the cursor: the click selects as usual.
        return false;
    }

    const Vector3 forward = (camera.GetTarget() - camera.GetPosition()).Normalized();
    placement.preview = DecalTransformAt(point, normal, forward);

    // Phase P4 scatter: dabs along the drag, `spacing` apart.
    if(m_decalScatter.enabled)
    {
        if(!ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {
            placement.lastDab.reset();
            return true;
        }

        if(!placement.lastDab || (point - *placement.lastDab).Length() >= m_decalScatter.spacing)
        {
            ScatterDecalsAt(scene, point, normal, forward);
            placement.lastDab = point;
        }

        return true;
    }

    if(ImGui::IsMouseClicked(ImGuiMouseButton_Left) && m_historySession && RenameSessionMatches(scene, *m_historySession) &&
        !HasBlockingObjectCreation() && !m_decalObjectCreationRequest)
    {
        // A decal placed on a moving physics body follows it (phase P2).
        DecalComponent decal = placement.decalTemplate;
        decal.parent = MovingBodyAt(owner->m_runtime.get(), hitSlot);
        m_decalObjectCreationRequest =
            DecalObjectCreationRequest{*placement.preview, decal, owner->GetRuntimeIdentity(), m_historyEpoch};
    }

    return true;
}

void Editor::DrawDecalOverlay(const IDemoScene& scene, ImDrawList& draw, const Matrix4& viewProjection, ImVec2 origin, ImVec2 size) const
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(m_decalPlacement.preview)
    {
        DrawDecalBox(draw, viewProjection, m_decalPlacement.preview->GetModelMatrix(), origin, size, IM_COL32(255, 200, 80, 230),
            "New decal");
    }

    if(!owner || !owner->m_runtime || !owner->m_runtime->GetFileScene().HasDocument())
    {
        return;
    }

    const auto selected = owner->GetObjectMetadata(static_cast<RenderObjectID>(m_selectedObject));
    const std::string selectedID = m_selectedObject != InvalidObjectSelection && selected ? selected->objectID : std::string();

    if(!m_showDecalBounds && selectedID.empty())
    {
        return;
    }

    const auto& mapping = owner->m_runtime->GetObjectMapping().idToRuntimeIndex;
    const auto& objects = owner->m_runtime->GetScene().GetSlots();

    // Every decal with "Show bounds" (a pass over the authored decals, only while the option is on); the selected one alone otherwise.
    owner->m_runtime->ForEachAuthored(&SceneObjectDocument::decal, "decal overlay",
        [&](const std::string& objectID, const DecalComponent&)
    {
        const bool isSelected = objectID == selectedID;

        if(!m_showDecalBounds && !isSelected)
        {
            return true;
        }

        const auto found = mapping.find(objectID);

        if(found == mapping.end() || found->second >= objects.size())
        {
            return true;
        }

        const Matrix4 model = objects[found->second].GetPresentationTransform().currentModel;
        const ImU32 color = isSelected ? IM_COL32(110, 200, 255, 240) : IM_COL32(200, 200, 200, 150);
        DrawDecalBox(draw, viewProjection, model, origin, size, color, isSelected ? selected->name.c_str() : nullptr);
        return true;
    });
}

std::optional<Editor::DecalObjectCreationRequest> Editor::TakeDecalObjectCreationRequest()
{
    return std::exchange(m_decalObjectCreationRequest, std::nullopt);
}

void Editor::OnDecalObjectCreationFailed(const std::string& error)
{
    m_meshCreationStatus = "Decal creation rejected: " + error;
    Log::Warning(m_meshCreationStatus);
}

std::optional<Editor::DecalMaterialCreationRequest> Editor::TakeDecalMaterialCreationRequest()
{
    if(m_decalMaterialCreationRequest)
    {
        return std::exchange(m_decalMaterialCreationRequest, std::nullopt);
    }

    if(auto relativePath = m_assetBrowser.TakeDecalMaterialCreationRequest())
    {
        return DecalMaterialCreationRequest{std::move(*relativePath), DecalMaterialData{}, std::string()};
    }

    return std::nullopt;
}

void Editor::OnDecalMaterialCreated(IDemoScene& scene, const DecalMaterialCreationRequest& request, const std::string& reference,
    const std::string& error)
{
    if(!error.empty() || reference.empty())
    {
        m_decalEditStatus = "Decal material creation failed: " + (error.empty() ? std::string("unknown error") : error);
        Log::Warning(m_decalEditStatus);
        return;
    }

    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(request.assignToObject.empty() || !owner)
    {
        return;
    }

    const auto selection = owner->GetObjectMetadata(request.assignToObject);
    SceneObjectMetadata inspected;
    SceneObjectDocument object;

    if(!selection || !InspectSelection(*owner, inspected, object) || inspected.objectID != request.assignToObject || !object.decal)
    {
        return;
    }

    DecalComponent assigned = *object.decal;
    assigned.material = reference;
    CommitObjectDecal(scene, inspected, object.decal, assigned);
}
