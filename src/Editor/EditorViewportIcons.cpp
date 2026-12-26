#include "Editor.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Scene/Scene.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/Matter/MatterComponents.h"
#include "Ecs/Registry.h"
#include "imgui_internal.h"
#include "ImGuizmo.h"
#include <algorithm>

namespace
{
    // Screen position of a world point in front of the camera; nullopt behind it or for non-finite input.
    std::optional<ImVec2> ProjectPoint(const Matrix4& viewProjection, const Vector3& point, ImVec2 origin, ImVec2 size)
    {
        float clip[4]{};

        for(size_t row = 0; row < 4; ++row)
        {
            clip[row] = viewProjection.m[row][0] * point.x + viewProjection.m[row][1] * point.y +
                viewProjection.m[row][2] * point.z + viewProjection.m[row][3];
        }

        if(!std::isfinite(clip[0]) || !std::isfinite(clip[1]) || !std::isfinite(clip[3]) || clip[3] <= 0.000001f)
        {
            return std::nullopt;
        }

        return ImVec2(origin.x + (clip[0] / clip[3] + 1.0f) * 0.5f * size.x,
            origin.y + (1.0f - clip[1] / clip[3]) * 0.5f * size.y);
    }
}

void Editor::BuildViewportIcons(const IDemoScene& demoScene, const EditorIcons& icons)
{
    m_viewportIcons.clear();
    m_viewportListenerFacings.clear();
    m_viewportActiveListener.reset();
    m_viewportIconFrame = -1;
    m_viewportIconScene = 0;
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene);

    if(!owner || !owner->m_runtime || !owner->m_runtime->GetFileScene().HasDocument() ||
        m_viewportImage.size.x <= 0 || m_viewportImage.size.y <= 0 ||
        (!m_showCameraIcons && !m_showLightIcons && !m_showAudioIcons && !m_showMatterIcons))
    {
        return;
    }

    const auto& scene = demoScene.GetScene();
    const auto& mapping = owner->m_runtime->GetObjectMapping();
    const auto& objects = scene.GetSlots();

    if(!mapping.committed || mapping.structureRevision != scene.GetStructureRevision())
    {
        return;
    }

    const auto& camera = demoScene.GetViewSettings().GetCamera();
    const auto forward = camera.GetTarget() - camera.GetPosition();
    const auto right = Vector3::Cross(Vector3{0, 1, 0}, forward.Normalized());

    if(!std::isfinite(forward.Length()) || forward.Length() <= 0.000001f ||
        !std::isfinite(right.Length()) || right.Length() <= 0.000001f ||
        !std::isfinite(camera.GetNearPlane()) || !std::isfinite(camera.GetFarPlane()) ||
        camera.GetNearPlane() <= 0 || camera.GetFarPlane() <= camera.GetNearPlane() ||
        !std::isfinite(camera.GetVerticalFov()) || camera.GetVerticalFov() <= 0 ||
        camera.GetVerticalFov() >= 3.14159265f || !std::isfinite(camera.GetAspectRatio()) ||
        camera.GetAspectRatio() <= 0)
    {
        return;
    }

    const auto projection = camera.GetProjectionMatrix() * camera.GetViewMatrix();
    const auto& fileScene = owner->m_runtime->GetFileScene();
    const SceneEcsShadow* iconShadow = owner->m_runtime->GetEcsShadow();
    const ViewportIconSourceKey sourceKey{scene.GetIdentity(), owner->GetRuntimeIdentity(), scene.GetStructureRevision(),
        fileScene.GetEditRevision(), iconShadow ? iconShadow->Generation() : 0, iconShadow ? iconShadow->AuthoredCount() : 0,
        m_showCameraIcons, m_showLightIcons, m_showAudioIcons, m_showMatterIcons};

    // ECS phase 6 (6c): the key differs only by one in-place structural edit from it (same scene, runtime and toggles): its
    // removed slots' sources leave and an added object's source joins at the end (the document's new last object). An edit
    // that removes or adds an Audio Listener rebuilds (it may change which listener is active).
    const auto& structureEdit = owner->m_runtime->GetLastInPlaceStructureEdit();
    ViewportIconSourceKey patchedKey = m_viewportIconSourceKey.value_or(ViewportIconSourceKey{});
    patchedKey.structureRevision = structureEdit.toStructureRevision;
    patchedKey.editRevision = structureEdit.toEditRevision;
    patchedKey.registryGeneration = sourceKey.registryGeneration;
    patchedKey.authoredCount = sourceKey.authoredCount;
    bool patched = false;

    if(m_viewportIconSourceKey && *m_viewportIconSourceKey != sourceKey && patchedKey == sourceKey &&
        m_viewportIconSourceKey->structureRevision == structureEdit.fromStructureRevision &&
        m_viewportIconSourceKey->editRevision == structureEdit.fromEditRevision)
    {
        const auto removedListener = std::any_of(m_viewportIconSources.begin(), m_viewportIconSources.end(),
            [&](const ViewportIconSource& source)
            {
                return source.audioListener && std::find(structureEdit.removedSlots.begin(), structureEdit.removedSlots.end(),
                    source.objectIndex) != structureEdit.removedSlots.end();
            });
        // ECS phase 6 (6f): added objects anywhere in the document (an insertion), each found through its slot. ECS phase 8
        // (8k-3a): each is its entity's object, from the registry; the last in document order holds the largest order key.
        std::vector<std::pair<std::optional<SceneObjectDocument>, std::uint64_t>> added;
        bool addedListener = false;
        bool placeable = iconShadow != nullptr;

        for(const RenderObjectID slot : structureEdit.addedSlots)
        {
            std::optional<SceneObjectDocument> object = owner->m_runtime->ExtractAuthoredObject(owner->m_runtime->GetSlotEntity(slot));
            const std::uint64_t orderKey = owner->m_runtime->GetSlotOrderKey(slot);
            const bool last = object && iconShadow && orderKey != 0 && orderKey == iconShadow->LastOrderKey();
            placeable = placeable && object && (last || (orderKey != 0 && !m_viewportIconSources.empty() &&
                m_viewportIconSources.front().orderKey != 0));
            addedListener = addedListener || (object && object->audioListener.has_value());
            added.emplace_back(std::move(object), last ? (std::numeric_limits<std::uint64_t>::max)() : orderKey);
        }

        if(!removedListener && !addedListener && placeable)
        {
            // A removed slot's source stays in place, retired (an index past every slot, which the loop below skips), until
            // the next rebuild; erasing would move every later source.
            // ECS phase 7 (7g-3): one pass for the removals and one merge for the additions (a subtree edit adds or removes
            // many objects; per-object scans of every source were quadratic).
            ViewportIconSource* const sources = m_viewportIconSources.data();
            if(!structureEdit.removedSlots.empty())
            {
                std::vector<std::uint8_t> removedSlots(objects.size(), 0);

                for(const RenderObjectID slot : structureEdit.removedSlots)
                {
                    if(slot < removedSlots.size())
                    {
                        removedSlots[slot] = 1;
                    }
                }

                const std::uint8_t* const removed = removedSlots.data();
                const std::size_t slotCount = removedSlots.size();

                for(std::size_t index = 0; index < m_viewportIconSources.size(); ++index)
                {
                    if(sources[index].objectIndex < slotCount && removed[sources[index].objectIndex])
                    {
                        sources[index].objectIndex = (std::numeric_limits<std::size_t>::max)();
                    }
                }
            }

            // The new sources, each with the key it sorts by (the document's last object goes last) and the key it keeps.
            struct Arriving
            {
                std::uint64_t sortKey;
                ViewportIconSource source;
            };
            std::vector<Arriving> arrivingSources;

            for(std::size_t addedIndex = 0; addedIndex < structureEdit.addedSlots.size(); ++addedIndex)
            {
                const RenderObjectID slot = structureEdit.addedSlots[addedIndex];
                const auto& object = *added[addedIndex].first;
                const std::uint64_t orderKey = added[addedIndex].second;
                const bool showCamera = object.camera && m_showCameraIcons;
                const bool showLight = object.light && m_showLightIcons;
                const bool showSource = object.audioSource && m_showAudioIcons;
                const bool showMatter = object.matterEmitter && m_showMatterIcons;

                if(showCamera || showLight || showSource || showMatter)
                {
                    ViewportIconSource source;
                    source.objectIndex = slot;
                    source.audioSource = showSource;
                    source.matterEmitter = showMatter;

                    if(showCamera || showLight)
                    {
                        source.cameraOrLight = SceneObjectIcon(showCamera, showLight ? &*object.light : nullptr);
                    }

                    source.orderKey = orderKey == (std::numeric_limits<std::uint64_t>::max)() ?
                        owner->m_runtime->GetSlotOrderKey(slot) : orderKey;
                    arrivingSources.push_back({orderKey, source});
                }
            }

            if(!arrivingSources.empty())
            {
                // Document order: each before the first source that follows it (stable among equal keys, as one by one).
                std::stable_sort(arrivingSources.begin(), arrivingSources.end(),
                    [](const Arriving& left, const Arriving& right) { return left.sortKey < right.sortKey; });
                std::vector<ViewportIconSource> merged;
                merged.reserve(m_viewportIconSources.size() + arrivingSources.size());
                const ViewportIconSource* const existing = m_viewportIconSources.data();
                const std::size_t existingCount = m_viewportIconSources.size();
                std::size_t next = 0;

                for(const Arriving& arrivingSource : arrivingSources)
                {
                    while(next < existingCount && existing[next].orderKey < arrivingSource.sortKey)
                    {
                        merged.push_back(existing[next++]);
                    }

                    merged.push_back(arrivingSource.source);
                }

                for(; next < existingCount; ++next)
                {
                    merged.push_back(existing[next]);
                }

                m_viewportIconSources.swap(merged);
            }

            m_viewportIconSourceKey = sourceKey;
            patched = true;
            ++m_viewportIconSourcePatches;
        }
    }

    // Every document edit (components, the enabled listener) changes the edit revision; structure changes and runtime
    // replacement change the runtime slots, which the other key fields cover.
    std::vector<Ecs::Entity> ordered;
    const Ecs::Registry* registry = !patched && m_viewportIconSourceKey != sourceKey ?
        owner->m_runtime->GetCurrentRegistry(ordered) : nullptr;

    // ECS phase 6 (6c): an order reader on the registry: the sources from the entities' Camera, Light and Audio components in
    // document order (the active listener is the first enabled one), at their render slots.
    if(registry)
    {
        ++m_viewportIconSourceRebuilds;
        m_viewportIconSources.clear();
        bool activeFound = false;

        for(const Ecs::Entity entity : ordered)
        {
            const auto* camera = registry->TryGet<CameraComponent>(entity);
            const auto* light = registry->TryGet<LightComponent>(entity);
            const auto* audioSource = registry->TryGet<AudioSourceComponent>(entity);
            const auto* audioListener = registry->TryGet<AudioListenerComponent>(entity);
            const bool active = !activeFound && audioListener && audioListener->enabled;
            activeFound = activeFound || active;
            const bool showCamera = camera && m_showCameraIcons;
            const bool showLight = light && m_showLightIcons;
            const bool showSource = audioSource && m_showAudioIcons;
            const bool showListener = audioListener && m_showAudioIcons;
            const bool showMatter = m_showMatterIcons && registry->TryGet<MatterEmitterComponent>(entity) != nullptr;

            if(!showCamera && !showLight && !showSource && !showListener && !showMatter)
            {
                continue;
            }

            ViewportIconSource source;
            source.objectIndex = registry->Get<SceneEcs::RenderSlot>(entity).slot;
            source.orderKey = registry->Get<SceneEcs::DocumentOrder>(entity).key;
            source.audioSource = showSource;
            source.matterEmitter = showMatter;
            source.audioListener = showListener;
            source.activeListener = active;

            if(showCamera || showLight)
            {
                source.cameraOrLight = SceneObjectIcon(showCamera, showLight ? light : nullptr);
            }

            m_viewportIconSources.push_back(source);
        }


        m_viewportIconSourceKey = sourceKey;
    }

    if(!patched && m_viewportIconSourceKey != sourceKey)
    {
        ++m_viewportIconSourceRebuilds;
    }

    if(!registry && !patched && m_viewportIconSourceKey != sourceKey)
    {
        // The registry is not current: the document's objects (counted; a released document has none: refused, reported).
        owner->m_runtime->CountDocumentFallback("viewport icons");
        const auto& documentObjects = fileScene.GetDocument().objects;
        m_viewportIconSources.clear();
        const auto* activeListener = FindActiveAudioListener(documentObjects);

        for(const auto& object : documentObjects)
        {
            const bool showCamera = object.camera && m_showCameraIcons;
            const bool showLight = object.light && m_showLightIcons;
            const bool showSource = object.audioSource && m_showAudioIcons;
            const bool showListener = object.audioListener && m_showAudioIcons;
            const bool showMatter = object.matterEmitter && m_showMatterIcons;

            if(!showCamera && !showLight && !showSource && !showListener && !showMatter)
            {
                continue;
            }

            const auto found = mapping.idToRuntimeIndex.find(object.id);

            if(found == mapping.idToRuntimeIndex.end())
            {
                continue;
            }

            ViewportIconSource source;
            source.objectIndex = found->second;
            source.audioSource = showSource;
            source.audioListener = showListener;
            source.activeListener = &object == activeListener;
            source.matterEmitter = showMatter;

            if(showCamera || showLight)
            {
                source.cameraOrLight = SceneObjectIcon(showCamera, showLight ? &*object.light : nullptr);
            }

            m_viewportIconSources.push_back(source);
        }

        m_viewportIconSourceKey = sourceKey;
    }

    for(const auto& source : m_viewportIconSources)
    {
        if(source.objectIndex >= objects.size())
        {
            continue;
        }

        const auto model = objects[source.objectIndex].GetPresentationModel();
        const auto anchor = ViewportIcons::WorldAnchor(model);

        if(!anchor)
        {
            continue;
        }

        const float screenSize = ViewportIcons::ScreenSize(camera.GetPosition(), *anchor, ImGui::GetFontSize());
        // Audio icons beside a camera/light icon are offset so both stay visible and pickable.
        float offset = 0;
        const auto addIcon = [&](EditorIcon artwork)
        {
            ViewportIcons::Icon candidate;
            candidate.objectIndex = source.objectIndex;
            candidate.artwork = artwork;

            if(!ViewportIcons::Project(projection, *anchor, m_viewportImage.position, m_viewportImage.size,
                icons.GetSize(artwork, screenSize), candidate))
            {
                return false;
            }

            candidate.minimum.x += offset;
            candidate.maximum.x += offset;
            candidate.pickable = candidate.pickable && candidate.maximum.x <= m_viewportImage.position.x + m_viewportImage.size.x;
            m_viewportIcons.push_back(candidate);
            offset += (candidate.maximum.x - candidate.minimum.x) * 0.9f;
            return true;
        };

        if(source.cameraOrLight)
        {
            addIcon(*source.cameraOrLight);
        }

        if(source.audioSource)
        {
            addIcon(EditorIcon::AudioSource);
        }

        if(source.matterEmitter)
        {
            addIcon(EditorIcon::MatterEmitter);
        }

        if(source.audioListener && addIcon(EditorIcon::AudioListener))
        {
            const auto& icon = m_viewportIcons.back();

            if(source.activeListener)
            {
                m_viewportActiveListener = icon.objectIndex;
            }

            const Vector3 facing{model.m[0][2], model.m[1][2], model.m[2][2]};
            const float length = facing.Length();

            if(std::isfinite(length) && length > 0.000001f)
            {
                // A fixed 1 m facing line from the object's position along its presented forward (+Z).
                const Vector3 tip = *anchor + facing * (1.0f / length);
                const auto start = ProjectPoint(projection, *anchor, m_viewportImage.position, m_viewportImage.size);
                const auto end = ProjectPoint(projection, tip, m_viewportImage.position, m_viewportImage.size);

                if(start && end)
                {
                    // The line starts under its icon, which may sit beside a camera or light icon.
                    const float shift = (icon.minimum.x + icon.maximum.x) * 0.5f - start->x;
                    m_viewportListenerFacings.push_back({ImVec2(start->x + shift, start->y),
                        ImVec2(end->x + shift, end->y),
                        source.activeListener});
                }
            }
        }
    }

    std::sort(m_viewportIcons.begin(), m_viewportIcons.end(), ViewportIcons::Behind);
    m_viewportIconScene = scene.GetIdentity();
    m_viewportIconRuntime = owner->GetRuntimeIdentity();
    m_viewportIconRevision = scene.GetStructureRevision();
    m_viewportIconFrame = ImGui::GetFrameCount();
}

std::optional<size_t> Editor::PickViewportIcon(const IDemoScene& scene, ImVec2 mouse) const
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(m_viewportIconFrame != ImGui::GetFrameCount() || m_viewportIconScene != scene.GetScene().GetIdentity() ||
        !owner || m_viewportIconRuntime != owner->GetRuntimeIdentity() ||
        m_viewportIconRevision != scene.GetScene().GetStructureRevision())
    {
        return std::nullopt;
    }

    return ViewportIcons::Pick(m_viewportIcons, mouse);
}

void Editor::DrawViewportTools(IDemoScene& scene, const EditorIcons& icons, bool viewportWasFocused)
{
    // Game Play hides selection, gizmos and icons; picking cannot select through the game view.
    if(IsGamePlaying() && m_viewportImage.size.x > 0 && m_viewportImage.size.y > 0)
    {
        DrawLoadingScreen(*ImGui::GetForegroundDrawList(), m_viewportImage.position, m_viewportImage.size);
    }

    if(m_viewportImage.size.x <= 0 || m_viewportImage.size.y <= 0 || IsGamePlaying())
    {
        m_viewportGizmoInteractive = false;
        m_viewportIcons.clear();
        m_viewportListenerFacings.clear();
        m_viewportActiveListener.reset();
        m_viewportIconFrame = -1;
        m_viewportIconScene = 0;

        // M9.6: the pathing overlay is what Play is for, so it stays over the game view when asked for. Display only, no input.
        const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

        if(owner && owner->m_runtime && owner->m_runtime->GetFileScene().HasDocument() && m_viewportImage.size.x > 0 && m_viewportImage.size.y > 0)
        {
            ImDrawList* draw = ImGui::GetForegroundDrawList();
            const ImVec2 end(m_viewportImage.position.x + m_viewportImage.size.x, m_viewportImage.position.y + m_viewportImage.size.y);
            draw->PushClipRect(m_viewportImage.position, end, true);
            const auto& camera = scene.GetViewSettings().GetCamera();
            DrawPathingOverlay(*owner, *draw, camera.GetProjectionMatrix() * camera.GetViewMatrix(), m_viewportImage.position, m_viewportImage.size);
            draw->PopClipRect();
        }
        else if(m_audioSystem)
        {
            m_audioSystem->SetPathingVisualization(false);
        }

        return;
    }

    // Keep the original input-less viewport window and layer gizmos above the icons.
    // No ImGui item, input capture, or renderer target is introduced by the overlay.
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGui::Begin("Scene Viewport", nullptr, flags);
    auto* draw = ImGui::GetWindowDrawList();
    auto& layers = m_viewportIconLayers;
    layers.Split(draw, 2);
    layers.SetCurrentChannel(draw, 1);
    ImGui::End();

    if(!DrawLevelBoundsGizmo(scene))
    {
        DrawTransformGizmo(scene, m_viewportImage.size.x, m_viewportImage.size.y);
        DrawAreaLightSizeHandles(scene);
    }
    else
    {
        m_areaLightHandleDrag.reset();
        m_areaLightHandleCaptured = false;
    }

    // Gizmo manipulation may update an anchor, so rebuild after it, on every frame.
    EditorPhaseTiming::Scope iconListPhase(PhaseTiming(), EditorPhaseTiming::Phase::TailViewportIconList);
    BuildViewportIcons(scene, icons);
    iconListPhase.End();
    // Threads: an active Threads tool takes the viewport's clicks before object picking and the marquee; so does an armed decal
    // placement tool over a surface.
    if(!HandleAccumulationBrushInput(scene) && !HandleDecalPlacementInput(scene) && !HandleThreadsViewportInput(scene))
    {
        HandleViewportSelection(scene, m_viewportImage.size.x, m_viewportImage.size.y, viewportWasFocused);
    }

    ImGui::Begin("Scene Viewport", nullptr, flags);
    layers.SetCurrentChannel(draw, 0);
    const ImVec2 end(m_viewportImage.position.x + m_viewportImage.size.x,
        m_viewportImage.position.y + m_viewportImage.size.y);
    draw->PushClipRect(m_viewportImage.position, end, true);
    const auto& io = ImGui::GetIO();
    const bool allowHover = m_viewportHovered && !m_sceneOperationPending && !m_cameraLooking &&
        !m_panLeftHeld && !m_marqueeGesture && !ImGuizmo::IsUsing() &&
        !(m_viewportGizmoInteractive && m_selectedObject != InvalidObjectSelection && ImGuizmo::IsOver()) &&
        !io.MouseDown[ImGuiMouseButton_Right] && !io.MouseDown[ImGuiMouseButton_Middle] &&
        !ImGui::GetDragDropPayload() && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    const auto hovered = allowHover ? PickViewportIcon(scene, io.MousePos) : std::nullopt;
    const float outline = (std::max)(1.0f, ImGui::GetFontSize() / 13.0f);
    {
        const auto& camera = scene.GetViewSettings().GetCamera();
        const Matrix4 viewProjection = camera.GetProjectionMatrix() * camera.GetViewMatrix();
        DrawProbeVolumeOverlay(scene, *draw, viewProjection, m_viewportImage.position, m_viewportImage.size);
        DrawDecalOverlay(scene, *draw, viewProjection, m_viewportImage.position, m_viewportImage.size);
        DrawMatterOverlay(scene, *draw, viewProjection, m_viewportImage.position, m_viewportImage.size);
        DrawAccumulationBrushOverlay(*draw, viewProjection, m_viewportImage.position, m_viewportImage.size);
        DrawDecalBudgetReadout(scene, *draw, m_viewportImage.position);
        DrawThreadsOverlay(scene, *draw, viewProjection, m_viewportImage.position, m_viewportImage.size);
        DrawWeatherOverlay(scene, *draw, viewProjection, m_viewportImage.position, m_viewportImage.size);
        DrawLevelStreamingOverlay(scene, *draw, viewProjection, m_viewportImage.position, m_viewportImage.size);
        DrawCollisionOverlay(scene, *draw, viewProjection, m_viewportImage.position, m_viewportImage.size);
    }

    // Listener facing lines under the icons; the active listener is green, others grey.
    for(const auto& facing : m_viewportListenerFacings)
    {
        draw->AddLine(facing.start, facing.end, IM_COL32(10, 10, 10, 200), outline * 4.0f);
        draw->AddLine(facing.start, facing.end,
            facing.active ? IM_COL32(110, 230, 110, 255) : IM_COL32(160, 160, 160, 220), outline * 2.0f);
    }

    {
        EditorPhaseTiming::Scope iconDrawingPhase(PhaseTiming(), EditorPhaseTiming::Phase::TailViewportIconDrawing);

        // The sorted selection answers each icon's selection test in log time; a linear search grows with icons x selection.
        // Editor speed P7: kept by the Editor and rebuilt only when the selection changes (no copy and sort per frame).
        const auto& sortedSelection = SortedSelection();

        // One atlas binding for all the icons: otherwise every icon switches the texture and back, opening a draw command
        // each time. The batch ends with this block, before the clip rectangle is popped and the channels merge.
        const EditorIcons::Batch iconBatch(icons, *draw);

        for(const auto& icon : m_viewportIcons)
        {
            const ImVec2 size(icon.maximum.x - icon.minimum.x, icon.maximum.y - icon.minimum.y);
            const bool selected = icon.objectIndex == m_selectedObject ||
                std::binary_search(sortedSelection.begin(), sortedSelection.end(), icon.objectIndex);
            const bool over = hovered && *hovered == icon.objectIndex;
            const bool activeListener = icon.artwork == EditorIcon::AudioListener && m_viewportActiveListener == icon.objectIndex;
            const ImU32 tint = selected ? IM_COL32(255, 205, 90, 255) :
                over ? IM_COL32(120, 220, 255, 255) :
                activeListener ? IM_COL32(110, 230, 110, 255) : IM_COL32(235, 235, 235, 240);

            // A narrow dark halo keeps the light/tinted outline legible on bright scene pixels.
            for(const auto offset : {ImVec2(-outline, 0), ImVec2(outline, 0), ImVec2(0, -outline), ImVec2(0, outline)})
            {
                icons.Draw(*draw, icon.artwork, ImVec2(icon.minimum.x + offset.x, icon.minimum.y + offset.y),
                    size, IM_COL32(10, 10, 10, 230));
            }

            icons.Draw(*draw, icon.artwork, icon.minimum, size, tint);
        }
    }

    draw->PopClipRect();
    layers.Merge(draw);
    ImGui::End();
}
