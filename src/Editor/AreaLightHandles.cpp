#include "Editor.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Scene/Scene.h"
#include "Scene/LightComponent.h"
#include "imgui.h"
#include "ImGuizmo.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

// Area lights: viewport size handles. The selected Area Light shows a handle on the middle of each panel edge (a Disk: on its
// rim along +X); dragging one moves that edge (the opposite edge stays) by intersecting the mouse ray with the panel plane, and
// releasing commits the new width, height or diameter as one history entry through the inspector's own commit path. The flux
// is kept (the intensity is in lumens), so a resize changes only the luminance. Handles need the Lighting inspector's current
// target (they read its inspected value), so they only appear while the inspector shows the light.
namespace
{
    struct AreaHandleFrame
    {
        Vector3 centre;
        Vector3 tangent;
        Vector3 bitangent;
        Vector3 normal;
    };

    std::optional<AreaHandleFrame> RigidFrame(const Matrix4& model)
    {
        AreaHandleFrame frame;
        frame.centre = {model.m[0][3], model.m[1][3], model.m[2][3]};
        const Vector3 x{model.m[0][0], model.m[1][0], model.m[2][0]};
        const Vector3 y{model.m[0][1], model.m[1][1], model.m[2][1]};
        const float xLength = x.Length();
        const float yLength = y.Length();

        if(!(xLength > 1.0e-6f) || !(yLength > 1.0e-6f) || !std::isfinite(xLength) || !std::isfinite(yLength))
        {
            return std::nullopt;
        }

        frame.tangent = x * (1.0f / xLength);
        frame.normal = Vector3::Cross(frame.tangent, y * (1.0f / yLength)).Normalized();
        frame.bitangent = Vector3::Cross(frame.normal, frame.tangent);
        return frame;
    }

    std::optional<ImVec2> ProjectHandle(const Matrix4& viewProjection, const Vector3& point, ImVec2 origin, ImVec2 size)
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

        return ImVec2(origin.x + (clip[0] / clip[3] + 1.0f) * 0.5f * size.x, origin.y + (1.0f - clip[1] / clip[3]) * 0.5f * size.y);
    }

    // The world point where the mouse ray meets the panel plane; nullopt when the ray runs along or away from it.
    std::optional<Vector3> MouseOnPanelPlane(const Matrix4& inverseViewProjection, ImVec2 mouse, ImVec2 origin, ImVec2 size,
        const AreaHandleFrame& frame)
    {
        const float ndcX = (mouse.x - origin.x) / size.x * 2.0f - 1.0f;
        const float ndcY = 1.0f - (mouse.y - origin.y) / size.y * 2.0f;
        auto unproject = [&](float depth) -> std::optional<Vector3>
        {
            float world[4]{};

            for(size_t row = 0; row < 4; ++row)
            {
                world[row] = inverseViewProjection.m[row][0] * ndcX + inverseViewProjection.m[row][1] * ndcY +
                    inverseViewProjection.m[row][2] * depth + inverseViewProjection.m[row][3];
            }

            if(!std::isfinite(world[3]) || std::fabs(world[3]) < 1.0e-12f)
            {
                return std::nullopt;
            }

            return Vector3{world[0] / world[3], world[1] / world[3], world[2] / world[3]};
        };
        // Reversed or forward depth: either pair of planes gives the same ray.
        const auto nearPoint = unproject(0.25f);
        const auto farPoint = unproject(0.75f);

        if(!nearPoint || !farPoint)
        {
            return std::nullopt;
        }

        const Vector3 direction = *farPoint - *nearPoint;
        const float denominator = Vector3::Dot(direction, frame.normal);

        if(std::fabs(denominator) < 1.0e-9f)
        {
            return std::nullopt;
        }

        const float t = Vector3::Dot(frame.centre - *nearPoint, frame.normal) / denominator;
        return std::isfinite(t) ? std::optional<Vector3>(*nearPoint + direction * t) : std::nullopt;
    }
}

void Editor::DrawAreaLightSizeHandles(IDemoScene& demoScene)
{
    m_areaLightHandleCaptured = false;
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&demoScene);
    Scene& scene = demoScene.GetScene();

    if(!owner || m_selectedObject == InvalidObjectSelection || m_selectedObjects.size() > 1 || IsSceneEditingLocked() ||
        scene.HasPhysicsPresentation() || !m_lightInspection || !m_lightInspectedValue ||
        m_lightInspectedValue->type != LightType::Area || m_lightInspectionEpoch != m_historyEpoch || ImGuizmo::IsUsing() ||
        m_viewportImage.size.x <= 0.0f || m_viewportImage.size.y <= 0.0f)
    {
        m_areaLightHandleDrag.reset();
        return;
    }

    const auto& objects = static_cast<const Scene&>(scene).GetSlots();

    if(m_selectedObject >= objects.size() || m_lightInspection->runtimeIndex != m_selectedObject)
    {
        m_areaLightHandleDrag.reset();
        return;
    }

    const auto frame = RigidFrame(objects[m_selectedObject].GetPresentationTransform().currentModel);

    if(!frame)
    {
        m_areaLightHandleDrag.reset();
        return;
    }

    const LightComponent& light = *m_lightInspectedValue;
    const bool disk = light.areaShape == AreaLightShape::Disk;
    const Camera& camera = demoScene.GetViewSettings().GetCamera();
    const Matrix4 viewProjection = camera.GetProjectionMatrix() * camera.GetViewMatrix();
    const ImVec2 origin = m_viewportImage.position;
    const ImVec2 size = m_viewportImage.size;
    const ImGuiIO& io = ImGui::GetIO();

    // Handles: 0 +X edge, 1 -X edge, 2 +Y edge, 3 -Y edge (a Disk: only 0, its radius).
    const float halfWidth = 0.5f * (disk ? light.areaDiameter : light.areaWidth);
    const float halfHeight = 0.5f * (disk ? light.areaDiameter : light.areaHeight);
    const std::array<Vector3, 4> axes{frame->tangent, frame->tangent * -1.0f, frame->bitangent, frame->bitangent * -1.0f};
    const std::array<float, 4> halves{halfWidth, halfWidth, halfHeight, halfHeight};
    const int handleCount = disk ? 1 : 4;
    constexpr float HandleRadius = 6.0f;

    // Finish or follow a drag.
    if(m_areaLightHandleDrag)
    {
        m_areaLightHandleCaptured = true;
        const int handle = m_areaLightHandleDrag->handle;
        const auto hit = MouseOnPanelPlane(viewProjection.Inverse(), io.MousePos, origin, size, *frame);

        if(hit)
        {
            // The opposite edge stays: the new extent runs from it to the mouse along the handle's axis.
            const float along = Vector3::Dot(*hit - frame->centre, axes[handle]);
            const float extent = disk ? 2.0f * along : along + halves[handle];
            m_areaLightHandleDrag->value = (std::clamp)(extent, LightComponent::MinimumAreaSize, LightComponent::MaximumAreaSize);
        }

        if(!ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {
            LightComponent edited = light;
            float& field = disk ? edited.areaDiameter : handle < 2 ? edited.areaWidth : edited.areaHeight;
            field = m_areaLightHandleDrag->value;
            m_areaLightHandleDrag.reset();

            if(edited != light)
            {
                CommitObjectLight(demoScene, *m_lightInspection, light, edited);
            }

            return;
        }
    }

    ImGui::Begin("Scene Viewport", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);
    const bool canStart = m_viewportHovered && !m_marqueeGesture && !m_cameraLooking && !m_panLeftHeld &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) && !ImGui::GetDragDropPayload() && !ImGuizmo::IsOver();

    for(int handle = 0; handle < handleCount; ++handle)
    {
        // While dragging, the moved edge follows the draft extent.
        float half = halves[handle];
        Vector3 centre = frame->centre;

        if(m_areaLightHandleDrag && m_areaLightHandleDrag->handle == handle)
        {
            half = disk ? 0.5f * m_areaLightHandleDrag->value : m_areaLightHandleDrag->value - halves[handle];
        }

        const auto screen = ProjectHandle(viewProjection, centre + axes[handle] * half, origin, size);

        if(!screen)
        {
            continue;
        }

        const float dx = io.MousePos.x - screen->x;
        const float dy = io.MousePos.y - screen->y;
        const bool hovered = canStart && dx * dx + dy * dy <= (HandleRadius + 2.0f) * (HandleRadius + 2.0f);
        const bool active = m_areaLightHandleDrag && m_areaLightHandleDrag->handle == handle;

        if(hovered && !m_areaLightHandleDrag)
        {
            m_areaLightHandleCaptured = true;

            if(ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            {
                m_areaLightHandleDrag = AreaLightHandleDrag{handle, disk ? light.areaDiameter : handle < 2 ? light.areaWidth : light.areaHeight};
            }
        }

        const ImU32 fill = active ? IM_COL32(255, 210, 90, 255) : hovered ? IM_COL32(255, 240, 160, 255) : IM_COL32(255, 200, 60, 220);
        draw->AddCircleFilled(*screen, HandleRadius, fill);
        draw->AddCircle(*screen, HandleRadius, IM_COL32(20, 20, 20, 255), 0, 1.5f);
    }

    if(m_areaLightHandleDrag)
    {
        char label[64];
        std::snprintf(label, sizeof(label), "%.3f m", m_areaLightHandleDrag->value);
        draw->AddText(ImVec2(io.MousePos.x + 12.0f, io.MousePos.y - 18.0f), IM_COL32(255, 240, 160, 255), label);
    }

    draw->PopClipRect();
    ImGui::End();
}
