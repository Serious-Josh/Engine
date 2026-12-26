#pragma once

#include "Editor/AssetPreviewStageRequest.h"
#include "Editor/MeshDragPayload.h"
#include "Renderer/Preview/MaterialPreviewRequest.h"

#include "imgui.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

class Renderer;

// Asset editor stage 2: whether asset tabs open in the Full view (ENGINE_ASSET_PREVIEW_FULL=1, D9) or in Fast (the default until
// the Full view is signed off). Full stays available from the tab's toolbar either way. Read once.
bool AssetPreviewTabsOpenInFull();

// Asset editor tabs AE2/AE8: one viewer's view of a material preview (the Inspector's, or an asset tab's). The material
// session supplies the material part of the request; the viewport adds its own view and gives the combined request its
// own revision, so two viewers of one material keep their own views.
//
// The Inspector's viewport is the fixed 256x256 sphere turned by dragging (Draw). An asset tab's viewport is interactive
// (DrawInteractive): it fills its area, orbits a camera, and offers draw modes, lighting presets, preview shapes, a
// ground plane, a stats overlay and, for meshes, the level of detail, bounds, normals and UV overlays.
class AssetPreviewViewport
{
public:
    // The request to render for this viewer: `source` (the session's material request, or empty) with this viewport's
    // view. The revision changes whenever the material or the view does.
    const std::optional<MaterialPreviewRequest>& Compose(const std::optional<MaterialPreviewRequest>& source);

    // P5-1: the mesh slot the Fast view draws with the request's material (-1: all).
    void SetMeshSlot(int slot) noexcept
    {
        m_view.meshSlot = slot;
    }

    // The Inspector: the preview image (when it shows this viewer's material) in a size x size square at the cursor;
    // drag with the left button to turn the material, double-click to reset.
    void Draw(float size, const std::optional<MaterialPreviewImage>& image);

    // What an asset tab's viewport needs besides the image.
    struct InteractiveContext
    {
        Renderer* renderer = nullptr;
        // A mesh tab previews its own mesh (shape fixed); a material tab may take a mesh dropped from the Asset Browser.
        bool meshTab = false;
        // Validates a dropped mesh; returns its asset reference, or empty with the error filled in.
        std::function<std::optional<std::string>(const MeshDragPayload&, std::string& error)> validateMesh;
        // The stats overlay's material lines (material tabs).
        std::string materialFeatures;
        unsigned int materialTextures = 0;
        // Asset editor stage 2: the Full view's state and image (null: no Full view, as for the Inspector).
        const AssetPreviewStageStatus* fullView = nullptr;
        // Matter MP3b: a Substance tab (the studio view only: no Fast view, shapes, ground switch or stats), and what it draws in
        // the image's top-left corner (the sprite swatch).
        bool substanceTab = false;
        std::function<void(const ImVec2& corner)> drawCorner;
    };
    // Fills the current window's remaining area: a toolbar row, then the image with orbit input and overlays.
    void DrawInteractive(const std::optional<MaterialPreviewImage>& image, const InteractiveContext& context);

    // Turns this viewport interactive (an asset tab's); a mesh tab passes its mesh, previewed in place of a shape.
    void MakeInteractive(const std::string& meshReference = {});
    // Matter MP3b: a Substance tab's viewport: interactive, always the Full (studio) view, framed on the emitter 2 m above the floor.
    void MakeInteractiveSubstance();
    bool IsInteractive() const noexcept
    {
        return m_interactive;
    }

    const MaterialPreviewView& GetView() const noexcept
    {
        return m_view;
    }

    // Asset editor stage 2: Full renders the asset with the engine's renderer (the project's lighting mode, real lights and
    // shadows); Fast is the lightweight preview renderer of stage 1. Tabs open in Fast and render Full only when it is picked
    // (ENGINE_ASSET_PREVIEW_FULL=1: tabs open in Full, D9).
    bool IsFullView() const noexcept
    {
        return m_interactive && m_fullView;
    }

    AssetPreviewLighting GetFullLighting() const noexcept
    {
        return m_fullLighting;
    }

    float GetTimeOfDayHours() const noexcept
    {
        return m_timeOfDayHours;
    }

    // The Full view's volumetrics and wind controls, copied into the stage request.
    void FillStageRequest(AssetPreviewStageRequest& request) const
    {
        request.lighting = m_fullLighting;
        request.timeOfDayHours = m_timeOfDayHours;
        request.volumetrics = m_volumetrics;
        request.hazeDensity = m_hazeDensity;
        request.wind = m_wind;
        request.windStrength = m_windStrength;
        request.windDirectionDegrees = m_windDirectionDegrees;
    }

    void ResetView();

private:
#if defined(ENGINE_HAS_VERIFICATION)
    friend class AssetEditorTabsVerification;
#endif
    std::optional<MaterialPreviewRequest> m_request;
    std::string m_identity;
    std::filesystem::path m_project;
    std::uint64_t m_revision = 0;
    std::uint64_t m_sourceRevision = 0;

    // The Inspector's sphere rotation.
    float m_yaw = 0.0f;
    float m_pitch = 0.0f;
    bool m_viewDirty = false;

    // Asset tabs.
    bool m_interactive = false;
    bool m_meshTab = false;
    bool m_substanceTab = false;
    MaterialPreviewView m_view = DefaultMaterialPreviewView();
    // The mesh dropped onto a material tab's viewport (the Mesh shape), kept when another shape is picked.
    std::string m_droppedMesh;
    std::string m_dropError;
    bool m_showStats = false;
    bool m_showBounds = false;
    bool m_showNormals = false;
    bool m_showUVs = false;
    bool m_fullView = AssetPreviewTabsOpenInFull();
    AssetPreviewLighting m_fullLighting = AssetPreviewLighting::Studio;
    float m_timeOfDayHours = 10.0f;
    bool m_volumetrics = false;
    float m_hazeDensity = 0.02f;
    bool m_wind = false;
    float m_windStrength = 1.0f;
    float m_windDirectionDegrees = 0.0f;

    void DrawToolbar(const InteractiveContext& context);
    void HandleViewInput(const ImVec2& minimum, const ImVec2& size);
    void DrawOverlays(const ImVec2& minimum, const ImVec2& size, const InteractiveContext& context);
    void DrawStatistics(const ImVec2& minimum, const InteractiveContext& context);
    void AcceptMeshDrop(const InteractiveContext& context);
};
