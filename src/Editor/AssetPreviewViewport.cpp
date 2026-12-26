#include "AssetPreviewViewport.h"

#include "Renderer/Renderer.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string_view>

bool AssetPreviewTabsOpenInFull()
{
    static const bool full = []
    {
        const char* setting = std::getenv("ENGINE_ASSET_PREVIEW_FULL");
        return setting != nullptr && std::string_view(setting) == "1";
    }();
    return full;
}

namespace
{
    constexpr float MinimumDistance = 0.3f;
    constexpr float MaximumDistance = 40.0f;

    // Projects a point in preview space to the viewport; false behind the camera.
    bool Project(const Matrix4& viewProjection, const Vector3& point, const ImVec2& minimum, const ImVec2& size,
        ImVec2& screen)
    {
        const auto& m = viewProjection.m;
        const float x = m[0][0] * point.x + m[0][1] * point.y + m[0][2] * point.z + m[0][3];
        const float y = m[1][0] * point.x + m[1][1] * point.y + m[1][2] * point.z + m[1][3];
        const float w = m[3][0] * point.x + m[3][1] * point.y + m[3][2] * point.z + m[3][3];

        if(w <= 1.0e-4f)
        {
            return false;
        }

        screen = ImVec2(minimum.x + (x / w * 0.5f + 0.5f) * size.x, minimum.y + (0.5f - y / w * 0.5f) * size.y);
        return true;
    }

    std::string FormatBytes(std::uint64_t bytes)
    {
        if(bytes >= 1024ull * 1024ull)
        {
            return std::format("{:.1f} MiB", double(bytes) / (1024.0 * 1024.0));
        }

        return std::format("{:.0f} KiB", double(bytes) / 1024.0);
    }

    const char* DrawModeName(MaterialPreviewDrawMode mode)
    {
        switch(mode)
        {
        case MaterialPreviewDrawMode::Unlit:
            return "Unlit";
        case MaterialPreviewDrawMode::Wireframe:
            return "Wireframe";
        case MaterialPreviewDrawMode::ShadedWireframe:
            return "Shaded Wireframe";
        default:
            return "Lit";
        }
    }

    const char* ShapeName(MaterialPreviewShape shape)
    {
        switch(shape)
        {
        case MaterialPreviewShape::Cube:
            return "Cube";
        case MaterialPreviewShape::Plane:
            return "Plane";
        case MaterialPreviewShape::Cylinder:
            return "Cylinder";
        case MaterialPreviewShape::Mesh:
            return "Dropped mesh";
        default:
            return "Sphere";
        }
    }
}

const std::optional<MaterialPreviewRequest>& AssetPreviewViewport::Compose(
    const std::optional<MaterialPreviewRequest>& source)
{
    if(!source)
    {
        m_request.reset();
        m_sourceRevision = 0;
        return m_request;
    }

    if(m_identity != source->materialIdentity || m_project != source->projectRoot)
    {
        ResetView();
        m_identity = source->materialIdentity;
        m_project = source->projectRoot;
    }

    if(!m_request || m_sourceRevision != source->revision || m_viewDirty)
    {
        m_request = source;
        m_request->yaw = m_yaw;
        m_request->pitch = m_pitch;

        if(m_interactive)
        {
            m_request->view = m_view;
        }

        m_request->revision = ++m_revision;
        m_sourceRevision = source->revision;
        m_viewDirty = false;
    }

    m_request->dependencyRevision = source->dependencyRevision;
    return m_request;
}

void AssetPreviewViewport::MakeInteractive(const std::string& meshReference)
{
    m_interactive = true;
    m_meshTab = !meshReference.empty();

    if(m_meshTab)
    {
        m_view.shape = MaterialPreviewShape::Mesh;
        m_view.meshReference = meshReference;
    }

    m_viewDirty = true;
}

namespace
{
    // Matter MP3b: the Substance view's framing: the floor to the emitter (1.2 m) with room for the splash, from 2.8 m: inside the
    // studio panels' 4 m ring, so each panel in view shows its lit face (from outside it, the camera sees their dark backs).
    void FrameSubstance(MaterialPreviewView& view)
    {
        view.yaw = MaterialPreviewView{}.yaw;
        view.pitch = 0.12f;
        view.distance = 2.8f;
        view.target[0] = 0.0f;
        view.target[1] = 0.6f;
        view.target[2] = 0.0f;
    }
}

void AssetPreviewViewport::MakeInteractiveSubstance()
{
    m_interactive = true;
    m_substanceTab = true;
    m_fullView = true;
    FrameSubstance(m_view);
    m_viewDirty = true;
}

void AssetPreviewViewport::ResetView()
{
    m_yaw = 0.0f;
    m_pitch = 0.0f;
    // The camera returns to its default; the tools (shape, draw mode, lighting, ground) stay.
    const MaterialPreviewView defaults = DefaultMaterialPreviewView();
    m_view.yaw = defaults.yaw;
    m_view.pitch = defaults.pitch;
    m_view.distance = defaults.distance;
    std::copy(std::begin(defaults.target), std::end(defaults.target), std::begin(m_view.target));

    if(m_substanceTab)
    {
        FrameSubstance(m_view);
    }

    m_viewDirty = true;
}

void AssetPreviewViewport::Draw(float size, const std::optional<MaterialPreviewImage>& image)
{
    if(size <= 0.0f)
    {
        return;
    }

    const bool matches = image && m_request && image->srv.ptr != 0 && image->projectRoot == m_request->projectRoot &&
        image->materialIdentity == m_request->materialIdentity;

    if(!matches)
    {
        ImGui::TextWrapped("Preview unavailable or pending.");
        return;
    }

    ImGui::PushID(m_request->materialIdentity.c_str());
    ImGui::InvisibleButton("Preview Rotation", ImVec2(size, size), ImGuiButtonFlags_MouseButtonLeft);
    ImGui::GetWindowDrawList()->AddImage(static_cast<ImTextureID>(image->srv.ptr), ImGui::GetItemRectMin(),
        ImGui::GetItemRectMax());

    if(ImGui::IsItemHovered() || ImGui::IsItemActive())
    {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    }

    const float previousYaw = m_yaw;
    const float previousPitch = m_pitch;

    if(ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
    {
        m_yaw = 0.0f;
        m_pitch = 0.0f;
    }
    else if(ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        const ImVec2 delta = ImGui::GetIO().MouseDelta;

        if(std::isfinite(delta.x) && std::isfinite(delta.y))
        {
            // Radians per logical mouse pixel, independent of frame time. With the fixed camera looking toward +Z,
            // subtract mouse deltas so the visible surface follows the screen-space drag.
            constexpr float sensitivity = 0.01f;
            constexpr float twoPi = 6.28318530718f;
            m_yaw = std::remainder(m_yaw - delta.x * sensitivity, twoPi);
            m_pitch = std::clamp(m_pitch - delta.y * sensitivity, -1.4f, 1.4f);
        }
    }

    if(previousYaw != m_yaw || previousPitch != m_pitch)
    {
        m_viewDirty = true;
    }

    ImGui::PopID();
}

void AssetPreviewViewport::DrawToolbar(const InteractiveContext& context)
{
    const MaterialPreviewView before = m_view;

    if(context.fullView && !context.substanceTab)
    {
        if(ImGui::RadioButton("Full", m_fullView))
        {
            m_fullView = true;
        }

        ImGui::SetItemTooltip("The engine's renderer: the project's lighting mode, real lights and shadows.");
        ImGui::SameLine();

        if(ImGui::RadioButton("Fast", !m_fullView))
        {
            m_fullView = false;
        }

        ImGui::SetItemTooltip("The lightweight preview renderer (as in the Inspector and the thumbnails).");
        ImGui::SameLine();
    }

    ImGui::SetNextItemWidth(ImGui::CalcTextSize("Shaded Wireframe").x + ImGui::GetFrameHeight() * 1.6f);

    if(ImGui::BeginCombo("##DrawMode", DrawModeName(m_view.drawMode)))
    {
        for(const auto mode : {MaterialPreviewDrawMode::Lit, MaterialPreviewDrawMode::Unlit,
            MaterialPreviewDrawMode::Wireframe, MaterialPreviewDrawMode::ShadedWireframe})
        {
            if(ImGui::Selectable(DrawModeName(mode), m_view.drawMode == mode))
            {
                m_view.drawMode = mode;
            }
        }

        ImGui::EndCombo();
    }

    ImGui::SetItemTooltip("Draw mode");
    ImGui::SameLine();

    // Stage 2: the Full view has three presets; the Fast view shows Project sky and Level environment as its analytic Sky (D8).
    if(context.fullView && m_fullView)
    {
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("Level environment").x + ImGui::GetFrameHeight() * 1.6f);

        if(ImGui::BeginCombo("##FullLighting", AssetPreviewLightingName(m_fullLighting)))
        {
            const struct
            {
                AssetPreviewLighting lighting;
                const char* tooltip;
            } presets[] = {
                {AssetPreviewLighting::Studio, "Three soft panel lights and a dim neutral environment."},
                {AssetPreviewLighting::ProjectSky, "The physical sky with a sun placed by the time of day."},
                {AssetPreviewLighting::LevelEnvironment,
                    "The open level's sky, sun, weather and exposure (not its geometry or local lights)."}};

            for(const auto& preset : presets)
            {
                if(ImGui::Selectable(AssetPreviewLightingName(preset.lighting), m_fullLighting == preset.lighting))
                {
                    m_fullLighting = preset.lighting;
                }

                ImGui::SetItemTooltip("%s", preset.tooltip);
            }

            ImGui::EndCombo();
        }

        ImGui::SetItemTooltip("Lighting (the Fast view shows the sky presets as its simple sky)");
        m_view.lighting = m_fullLighting == AssetPreviewLighting::Studio ? MaterialPreviewLighting::Studio :
            MaterialPreviewLighting::Sky;

        if(m_fullLighting == AssetPreviewLighting::ProjectSky)
        {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFrameHeight() * 5.0f);
            ImGui::SliderFloat("##TimeOfDay", &m_timeOfDayHours, 0.0f, 24.0f, "%.1f h");
            ImGui::SetItemTooltip("Time of day (solar hours)");
        }

        // Volumetrics and wind (Full only): haze in the preview's own small AIR domain; the mesh's wind profile.
        ImGui::SameLine();
        ImGui::Checkbox("Haze", &m_volumetrics);
        ImGui::SetItemTooltip("Volumetric haze around the asset (Level environment uses the level's haze settings)");

        if(m_volumetrics && m_fullLighting != AssetPreviewLighting::LevelEnvironment)
        {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFrameHeight() * 4.0f);
            ImGui::SliderFloat("##HazeDensity", &m_hazeDensity, 0.001f, 0.2f, "%.3f", ImGuiSliderFlags_Logarithmic);
            ImGui::SetItemTooltip("Haze density (1/m)");
        }

        ImGui::SameLine();
        ImGui::Checkbox("Wind", &m_wind);
        ImGui::SetItemTooltip("Wind through the mesh's wind profile (shapes and the ground do not move)");

        if(m_wind)
        {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFrameHeight() * 4.0f);
            ImGui::SliderFloat("##WindStrength", &m_windStrength, 0.0f, 2.0f, "%.2fx");
            ImGui::SetItemTooltip("Wind strength (1 = 5 m/s)");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFrameHeight() * 4.0f);
            ImGui::SliderFloat("##WindDirection", &m_windDirectionDegrees, 0.0f, 360.0f, "%.0f deg");
            ImGui::SetItemTooltip("Wind direction (0 = +X, 90 = +Z)");
        }
    }
    else
    {
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("Studio").x + ImGui::GetFrameHeight() * 1.6f);

        if(ImGui::BeginCombo("##Lighting", m_view.lighting == MaterialPreviewLighting::Sky ? "Sky" : "Studio"))
        {
            if(ImGui::Selectable("Studio", m_view.lighting == MaterialPreviewLighting::Studio))
            {
                m_view.lighting = MaterialPreviewLighting::Studio;
            }

            ImGui::SetItemTooltip("Three studio lights, as in the Inspector and the thumbnails.");

            if(ImGui::Selectable("Sky", m_view.lighting == MaterialPreviewLighting::Sky))
            {
                m_view.lighting = MaterialPreviewLighting::Sky;
            }

            ImGui::SetItemTooltip("An outdoor sky and sun (a fixed preset; the level's own sky is not used yet).");
            ImGui::EndCombo();
        }

        ImGui::SetItemTooltip("Lighting");
    }

    if(!context.meshTab && !context.substanceTab)
    {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("Dropped mesh").x + ImGui::GetFrameHeight() * 1.6f);

        if(ImGui::BeginCombo("##Shape", ShapeName(m_view.shape)))
        {
            for(const auto shape : {MaterialPreviewShape::Sphere, MaterialPreviewShape::Cube, MaterialPreviewShape::Plane,
                MaterialPreviewShape::Cylinder})
            {
                if(ImGui::Selectable(ShapeName(shape), m_view.shape == shape))
                {
                    m_view.shape = shape;
                    m_view.meshReference.clear();
                }
            }

            ImGui::BeginDisabled(m_droppedMesh.empty());

            if(ImGui::Selectable(ShapeName(MaterialPreviewShape::Mesh), m_view.shape == MaterialPreviewShape::Mesh))
            {
                m_view.shape = MaterialPreviewShape::Mesh;
                m_view.meshReference = m_droppedMesh;
            }

            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Drag a mesh from the Asset Browser onto the viewport to preview the material on it.");
            ImGui::EndCombo();
        }

        ImGui::SetItemTooltip("Preview shape (or drop a mesh onto the viewport)");
    }

    if(!context.substanceTab)
    {
        ImGui::SameLine();
        ImGui::Checkbox("Ground", &m_view.ground);
        ImGui::SameLine();
        ImGui::Checkbox("Stats", &m_showStats);
    }

    if(context.meshTab)
    {
        const auto* info = context.renderer ? context.renderer->GetMaterialPreviewMeshInfo(m_view.meshLevel) : nullptr;
        const unsigned int levels = info ? static_cast<unsigned int>(info->levels.size()) : 0u;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("LOD 00").x + ImGui::GetFrameHeight() * 1.6f);
        const std::string current = std::format("LOD {}", m_view.meshLevel);

        if(ImGui::BeginCombo("##Level", current.c_str()))
        {
            for(unsigned int level = 0; level < (std::max)(levels, 1u); ++level)
            {
                if(ImGui::Selectable(std::format("LOD {}", level).c_str(), m_view.meshLevel == level))
                {
                    m_view.meshLevel = level;
                }
            }

            ImGui::EndCombo();
        }

        ImGui::SetItemTooltip("Level of detail to show");
        ImGui::SameLine();
        ImGui::Checkbox("Bounds", &m_showBounds);
        ImGui::SameLine();
        ImGui::Checkbox("Normals", &m_showNormals);
        ImGui::SameLine();
        ImGui::Checkbox("UVs", &m_showUVs);
        ImGui::SameLine();
        ImGui::BeginDisabled();
        bool wind = false;
        ImGui::Checkbox("Wind", &wind);
        ImGui::EndDisabled();
        ImGui::SetItemTooltip(info && info->wind ? "This mesh bends in the wind. Its wind preview arrives in a later stage." :
            "This mesh has no wind (see the Wind section).");
    }

    if(!(before == m_view))
    {
        m_viewDirty = true;
    }
}

void AssetPreviewViewport::HandleViewInput(const ImVec2& minimum, const ImVec2& size)
{
    ImGui::SetCursorScreenPos(minimum);
    ImGui::InvisibleButton("##AssetView", size, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight |
        ImGuiButtonFlags_MouseButtonMiddle);
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    const ImGuiIO& io = ImGui::GetIO();
    const MaterialPreviewView before = m_view;

    if(hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
    {
        ResetView();
    }
    else if(active && std::isfinite(io.MouseDelta.x) && std::isfinite(io.MouseDelta.y))
    {
        if(ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {
            // Orbit: dragging right turns the camera left around the target, so the object follows the mouse.
            constexpr float sensitivity = 0.01f;
            constexpr float twoPi = 6.28318530718f;
            m_view.yaw = std::remainder(m_view.yaw + io.MouseDelta.x * sensitivity, twoPi);
            m_view.pitch = std::clamp(m_view.pitch + io.MouseDelta.y * sensitivity, -1.5f, 1.5f);
        }
        else if(ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle))
        {
            // Pan: the target slides along the camera's right and up axes, scaled so the surface tracks the cursor.
            const float worldPerPixel = 2.0f * m_view.distance * std::tan(0.65f * 0.5f) / (std::max)(size.y, 1.0f);
            const Vector3 forward{-std::sin(m_view.yaw) * std::cos(m_view.pitch), -std::sin(m_view.pitch),
                -std::cos(m_view.yaw) * std::cos(m_view.pitch)};
            const Vector3 right = Vector3::Cross(Vector3{0.0f, 1.0f, 0.0f}, forward).Normalized();
            const Vector3 up = Vector3::Cross(forward, right);
            const Vector3 move = right * (-io.MouseDelta.x * worldPerPixel) + up * (io.MouseDelta.y * worldPerPixel);
            m_view.target[0] += move.x;
            m_view.target[1] += move.y;
            m_view.target[2] += move.z;
        }
    }

    if(hovered && io.MouseWheel != 0.0f)
    {
        m_view.distance = std::clamp(m_view.distance * std::pow(0.88f, io.MouseWheel), MinimumDistance, MaximumDistance);
    }

    // F frames the shape (or mesh, which the renderer fits to the same unit sphere) again.
    if((hovered || ImGui::IsWindowFocused()) && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F, false))
    {
        const MaterialPreviewView defaults = DefaultMaterialPreviewView();
        m_view.distance = defaults.distance;
        std::copy(std::begin(defaults.target), std::end(defaults.target), std::begin(m_view.target));
    }

    if(hovered || active)
    {
        ImGui::SetMouseCursor(active && !ImGui::IsMouseDown(ImGuiMouseButton_Left) ? ImGuiMouseCursor_Hand :
            ImGuiMouseCursor_ResizeAll);
    }

    if(!(before == m_view))
    {
        m_viewDirty = true;
    }
}

void AssetPreviewViewport::AcceptMeshDrop(const InteractiveContext& context)
{
    if(context.meshTab || !context.validateMesh || !ImGui::BeginDragDropTarget())
    {
        return;
    }

    const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(MeshDragPayloadType);

    if(payload && payload->IsDelivery() && payload->Data && payload->DataSize == sizeof(MeshDragPayload))
    {
        MeshDragPayload mesh;
        std::memcpy(&mesh, payload->Data, sizeof(mesh));
        std::string error;
        const auto reference = context.validateMesh(mesh, error);

        if(reference)
        {
            m_droppedMesh = *reference;
            m_view.shape = MaterialPreviewShape::Mesh;
            m_view.meshReference = *reference;
            m_view.meshLevel = 0;
            m_dropError.clear();
            m_viewDirty = true;
        }
        else
        {
            m_dropError = error;
        }
    }

    ImGui::EndDragDropTarget();
}

void AssetPreviewViewport::DrawInteractive(const std::optional<MaterialPreviewImage>& image,
    const InteractiveContext& context)
{
    if(!m_interactive)
    {
        MakeInteractive();
    }

    ImGui::PushID(this);
    DrawToolbar(context);
    const ImVec2 minimum = ImGui::GetCursorScreenPos();
    const ImVec2 available = ImGui::GetContentRegionAvail();
    const ImVec2 size(std::floor((std::max)(available.x, 1.0f)), std::floor((std::max)(available.y, 1.0f)));

    // The renderer draws at the viewport's size (in pixels).
    const unsigned int width = static_cast<unsigned int>(size.x);
    const unsigned int height = static_cast<unsigned int>(size.y);

    if(m_view.width != width || m_view.height != height)
    {
        m_view.width = width;
        m_view.height = height;
        m_viewDirty = true;
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 maximum(minimum.x + size.x, minimum.y + size.y);
    const bool matches = image && m_request && image->srv.ptr != 0 && image->projectRoot == m_request->projectRoot &&
        image->materialIdentity == m_request->materialIdentity;

    // Stage 2: the Full view's image once it renders; the Fast image meanwhile and when it cannot.
    const AssetPreviewStageStatus* full = m_fullView ? context.fullView : nullptr;
    const bool showFull = full && full->state == AssetPreviewStageStatus::State::Ready && full->imageHandle != 0;

    if(showFull)
    {
        draw->AddImage(static_cast<ImTextureID>(full->imageHandle), minimum, maximum);
    }
    else if(matches)
    {
        draw->AddImage(static_cast<ImTextureID>(image->srv.ptr), minimum, maximum, ImVec2(0.0f, 0.0f),
            ImVec2(image->uvMax[0], image->uvMax[1]));
    }
    else
    {
        draw->AddRectFilled(minimum, maximum, IM_COL32(18, 18, 20, 255));
    }

    HandleViewInput(minimum, size);
    AcceptMeshDrop(context);
    draw->PushClipRect(minimum, maximum, true);
    DrawOverlays(minimum, size, context);

    if(context.drawCorner)
    {
        context.drawCorner(ImVec2(minimum.x + 8.0f, minimum.y + 8.0f));
    }

    // Status text: what the viewport is waiting for.
    std::string status;
    const auto* meshInfo = context.renderer && m_view.shape == MaterialPreviewShape::Mesh ?
        context.renderer->GetMaterialPreviewMeshInfo(m_view.meshLevel) : nullptr;

    if(meshInfo && meshInfo->loading)
    {
        status = "Loading mesh...";
    }
    else if(meshInfo && !meshInfo->error.empty())
    {
        status = "Mesh preview failed: " + meshInfo->error;
    }
    else if(!matches && !context.substanceTab)
    {
        status = "Rendering preview...";
    }

    if(showFull && !full->message.empty())
    {
        status += (status.empty() ? "" : "\n") + full->message;
    }

    if(full && !showFull)
    {
        const bool failed = full->state == AssetPreviewStageStatus::State::Failed;

        if(context.substanceTab)
        {
            status += (status.empty() ? "" : "\n") + (failed ? "Studio view unavailable: " + full->message :
                std::string("Preparing studio view..."));
        }
        else
        {
            status += (status.empty() ? "" : "\n") + (failed ? "Full view unavailable (showing Fast): " + full->message :
                std::string("Preparing full view..."));
        }
    }

    if(!m_dropError.empty())
    {
        status += (status.empty() ? "" : "\n") + ("Mesh drop rejected: " + m_dropError);
    }

    if(!status.empty())
    {
        draw->AddText(ImVec2(minimum.x + 10.0f, maximum.y - ImGui::GetTextLineHeightWithSpacing() * 2.0f),
            IM_COL32(220, 200, 140, 255), status.c_str());
    }

    if(m_showStats)
    {
        DrawStatistics(minimum, context);
    }

    draw->AddText(ImVec2(maximum.x - ImGui::CalcTextSize("LMB orbit  RMB/MMB pan  wheel zoom  F frame").x - 8.0f,
        maximum.y - ImGui::GetTextLineHeight() - 6.0f), IM_COL32(150, 150, 150, 160),
        "LMB orbit  RMB/MMB pan  wheel zoom  F frame");
    draw->PopClipRect();
    ImGui::PopID();
}

void AssetPreviewViewport::DrawOverlays(const ImVec2& minimum, const ImVec2& size, const InteractiveContext& context)
{
    if(!context.renderer || m_view.shape != MaterialPreviewShape::Mesh || !(m_showBounds || m_showNormals || m_showUVs))
    {
        return;
    }

    const auto* info = context.renderer->GetMaterialPreviewMeshInfo(m_view.meshLevel);

    if(!info || info->levels.empty())
    {
        return;
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    const MaterialPreviewCamera camera = ComputeMaterialPreviewCamera(m_view);

    if(m_showBounds)
    {
        const Vector3& low = info->boundsMin;
        const Vector3& high = info->boundsMax;
        const Matrix4& model = info->model;
        ImVec2 corners[8];
        bool visible = true;

        for(unsigned int corner = 0; corner < 8; ++corner)
        {
            const Vector3 local{corner & 1 ? high.x : low.x, corner & 2 ? high.y : low.y, corner & 4 ? high.z : low.z};
            const Vector3 point{model.m[0][0] * local.x + model.m[0][1] * local.y + model.m[0][2] * local.z + model.m[0][3],
                model.m[1][0] * local.x + model.m[1][1] * local.y + model.m[1][2] * local.z + model.m[1][3],
                model.m[2][0] * local.x + model.m[2][1] * local.y + model.m[2][2] * local.z + model.m[2][3]};
            visible = Project(camera.viewProjection, point, minimum, size, corners[corner]) && visible;
        }

        if(visible)
        {
            constexpr int edges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5},
                {2, 6}, {3, 7}};

            for(const auto& edge : edges)
            {
                draw->AddLine(corners[edge[0]], corners[edge[1]], IM_COL32(255, 200, 80, 220), 1.5f);
            }
        }
    }

    if(m_showNormals)
    {
        for(size_t index = 0; index + 1 < info->normalLines.size(); index += 2)
        {
            ImVec2 start;
            ImVec2 end;

            if(Project(camera.viewProjection, info->normalLines[index], minimum, size, start) &&
                Project(camera.viewProjection, info->normalLines[index + 1], minimum, size, end))
            {
                draw->AddLine(start, end, IM_COL32(110, 230, 255, 170));
            }
        }
    }

    if(m_showUVs)
    {
        // The UV layout in a square at the bottom right (0..1, v down as textures are stored).
        const float side = std::floor((std::min)(size.x, size.y) * 0.38f);
        const ImVec2 origin(minimum.x + size.x - side - 10.0f, minimum.y + size.y - side - 28.0f);
        draw->AddRectFilled(origin, ImVec2(origin.x + side, origin.y + side), IM_COL32(10, 10, 12, 210));
        draw->PushClipRect(origin, ImVec2(origin.x + side, origin.y + side), true);
        const auto uv = [&](size_t index)
        {
            return ImVec2(origin.x + info->uvTriangles[index] * side, origin.y + info->uvTriangles[index + 1] * side);
        };

        for(size_t index = 0; index + 5 < info->uvTriangles.size(); index += 6)
        {
            draw->AddTriangle(uv(index), uv(index + 2), uv(index + 4), IM_COL32(140, 220, 140, 150));
        }

        draw->PopClipRect();
        draw->AddRect(origin, ImVec2(origin.x + side, origin.y + side), IM_COL32(200, 200, 200, 200));
        draw->AddText(ImVec2(origin.x + 4.0f, origin.y + 2.0f), IM_COL32(200, 200, 200, 220),
            std::format("UV 0-1, LOD {}", info->sampledLevel).c_str());
    }
}

void AssetPreviewViewport::DrawStatistics(const ImVec2& minimum, const InteractiveContext& context)
{
    std::string text;

    if(context.meshTab)
    {
        const auto* info = context.renderer ? context.renderer->GetMaterialPreviewMeshInfo(m_view.meshLevel) : nullptr;

        if(info && !info->levels.empty())
        {
            const unsigned int level = (std::min)(m_view.meshLevel, unsigned(info->levels.size() - 1));
            const auto& shown = info->levels[level];
            const Vector3 extent = info->boundsMax - info->boundsMin;
            // Screen size: the bounding sphere's projected height as a share of the viewport (the measure levels of
            // detail switch on).
            const float radius = extent.Length() * 0.5f;
            const float normalizedRadius = radius > 0.0f ? 1.0f : 0.0f;
            const float screenSize = normalizedRadius / ((std::max)(m_view.distance, 1.0e-3f) * std::tan(0.65f * 0.5f));
            text = std::format("LOD {} of {}\n{} triangles, {} vertices\nLevel error {:.4g} m\n"
                "Bounds {:.3g} x {:.3g} x {:.3g} m\nScreen size {:.0f}%\nMaterial slots {}",
                level, info->levels.size(), shown.triangles, shown.vertices, shown.error, extent.x, extent.y, extent.z,
                (std::min)(screenSize, 9.99f) * 100.0f, info->materialSlots);
        }
        else
        {
            text = "Mesh not loaded";
        }
    }
    else
    {
        const auto statistics = context.renderer ? context.renderer->GetMaterialPreviewStatistics() :
            MaterialPreviewRenderer::InteractiveStatistics{};
        text = std::format("Features: {}\nTextures {} ({} on the GPU)\nPreview {}x{} (redrawn only on change)",
            context.materialFeatures.empty() ? std::string("none") : context.materialFeatures, statistics.textures,
            FormatBytes(statistics.textureBytes), m_view.width, m_view.height);
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 textSize = ImGui::CalcTextSize(text.c_str());
    const ImVec2 corner(minimum.x + 8.0f, minimum.y + 8.0f);
    draw->AddRectFilled(corner, ImVec2(corner.x + textSize.x + 12.0f, corner.y + textSize.y + 10.0f),
        IM_COL32(0, 0, 0, 160), 4.0f);
    draw->AddText(ImVec2(corner.x + 6.0f, corner.y + 5.0f), IM_COL32(225, 225, 225, 255), text.c_str());
}
