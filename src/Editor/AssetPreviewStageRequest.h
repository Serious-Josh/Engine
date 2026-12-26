#pragma once

#include "assets/MaterialAssetData.h"
#include "assets/SubstanceAsset.h"
#include "Renderer/Preview/MaterialPreviewRequest.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>

// Asset editor stage 2: the Full view's lighting presets (DESIGN.md section 3.1, S2-4). Studio: three rectangular Area Lights and
// a dim neutral environment. Project sky: the physical sky's defaults with a sun placed by the time of day. Level environment: the
// open level's sky, sun, moon, weather and exposure settings (not its geometry or local lights); Project sky without a level.
enum class AssetPreviewLighting : std::uint8_t
{
    Studio,
    ProjectSky,
    LevelEnvironment
};

inline const char* AssetPreviewLightingName(AssetPreviewLighting lighting)
{
    return lighting == AssetPreviewLighting::ProjectSky ? "Project sky" :
        lighting == AssetPreviewLighting::LevelEnvironment ? "Level environment" : "Studio";
}

// Matter MP3b (Josh's feedback #1, #2): a Substance tab's studio view. One emitter of the working substance, 2 m above the ground and
// pointing down, in a Matter Volume over the studio floor, drawn by the Matter renderer; the tab's Preview controls set the emitter.
struct SubstancePreviewRequest
{
    // The working copy (every edit shows before any save).
    SubstanceData substance;
    // Particles a second, the radius range (m), the launch speed range (m/s) and the cone's half angle (degrees).
    float rate = 200.0f;
    float radiusMinimum = 0.001f;
    float radiusMaximum = 0.002f;
    float speedMinimum = 0.5f;
    float speedMaximum = 1.5f;
    float spreadDegrees = 15.0f;
    // MP3c: a steady sideways wind (m/s, across the view), so drag differences (shape, drag factor, density) show as drift.
    float crosswind = 1.0f;
    // The spawn temperature and the air's (K).
    float spawnTemperature = 293.15f;
    float airTemperature = 293.15f;
    // Paused: the particles hold still (drawn as they are). A new serial clears them and starts again.
    bool paused = false;
    std::uint32_t restartSerial = 0;
};

// Asset editor stage 2 (build/asseteditors/stage2/DESIGN.md section 3): what the front asset tab's Full view shows. The Editor
// builds it each frame while a tab in Full is in front; the Engine's AssetPreviewStage renders it with the full renderer in the
// AssetPreview scene slot.
struct AssetPreviewStageRequest
{
    // The project the tab belongs to, and the asset's reference ("asset:<id>").
    std::filesystem::path projectRoot;
    std::string assetReference;
    bool meshTab = false;

    // The tab's orbit camera, shape (or mesh), level of detail, draw mode, lighting preset and ground, shared with the Fast view.
    MaterialPreviewView view;

    // The Full view's lighting preset, and the solar time (hours) of Project sky.
    AssetPreviewLighting lighting = AssetPreviewLighting::Studio;
    float timeOfDayHours = 10.0f;

    // Volumetrics (S2-5): haze around the asset in the preview's own AIR domain (64 x 32 x 64 cells of 0.25 m, D10); its
    // density in 1/m (Level environment uses the level's haze instead).
    bool volumetrics = false;
    float hazeDensity = 0.02f;

    // Wind (S2-6): the previewed mesh sways through its wind profile. Strength 0-2 x the 5 m/s reference wind, from a compass
    // direction (degrees, 0 = +X, 90 = +Z).
    bool wind = false;
    float windStrength = 1.0f;
    float windDirectionDegrees = 0.0f;

    // Material tabs: the session's working copy (published every frame it changes, before any save) and the saved document
    // (a change is a saved revision, which re-reads the material so structural fields apply).
    std::optional<MaterialAssetData> draft;
    std::string savedBytes;
    // Mesh tabs: each slot's default material as placement uses it (Engine::GetMeshDefaultMaterials: registered materials,
    // current source stamp); filled by the Engine.
    std::map<std::string, std::string> slotDefaults;
    // Matter MP3b: Substance tabs (the scene is the studio floor and the emitter; no asset mesh).
    std::optional<SubstancePreviewRequest> substance;
};

// What a Full image shows: a tab draws it only while it matches the tab, so a tab or shape switch never shows the previous
// asset's image for a frame.
struct AssetPreviewStageSubject
{
    std::string assetReference;
    MaterialPreviewShape shape = MaterialPreviewShape::Sphere;
    std::string meshReference;
    bool ground = true;
    // Matter MP3b: a Substance tab's view (its restarts show at once: the particles are cleared).
    bool substance = false;

    static AssetPreviewStageSubject Of(const AssetPreviewStageRequest& request)
    {
        return {request.assetReference, request.view.shape,
            request.view.shape == MaterialPreviewShape::Mesh ? request.view.meshReference : std::string(), request.view.ground,
            request.substance.has_value()};
    }

    bool operator==(const AssetPreviewStageSubject&) const = default;
};

// What the Full view is doing, for the tab's toolbar and badge (the Engine reports it after each frame).
struct AssetPreviewStageStatus
{
    enum class State
    {
        // No Full view in front, or released.
        Idle,
        // Loading the asset or building the scene: the tab shows the Fast view meanwhile.
        Preparing,
        Ready,
        // The Full view could not render; the tab shows the Fast view and `message` says why.
        Failed
    };

    State state = State::Idle;
    std::string message;
    // The renderer's scene image while Ready (the tab draws it).
    unsigned long long imageHandle = 0;
    unsigned int imageWidth = 0;
    unsigned int imageHeight = 0;
    AssetPreviewStageSubject subject;
};
