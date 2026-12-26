#pragma once

#include "Editor/AssetPreviewStageRequest.h"
#include "assets/AssetRecord.h"
#include "assets/SubstanceAsset.h"

#include "imgui.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

class ProjectPaths;
class ProjectAssetRegistry;

// Matter MP0: a substance's asset tab (AssetEditorTabs): every constant of the .substance file grouped as the design lists them
// (§6.2), the feature switches, the appearance, and a static preview swatch of the sprite. Save writes the file (the scene's
// substances reload from it, Engine's project watcher); Revert drops the unsaved changes. MP3b: the tab's viewport is the studio
// view (AssetPreviewStage: an emitter of the working copy over the floor, drawn by the Matter renderer); its Preview section sets
// that emitter.
class SubstanceEditorPanel
{
public:
    bool Load(const AssetRecord& record, const ProjectPaths& paths, std::string& error);
    void Draw(const ProjectAssetRegistry& registry);
    // MP3b: the sprite swatch, drawn in the studio view's top-left corner.
    void DrawSwatch(const ImVec2& corner) const;
    // MP3b: what the studio view shows (the working copy and the Preview section's emitter).
    SubstancePreviewRequest GetPreviewRequest() const;

    bool IsLoaded() const noexcept
    {
        return m_loaded;
    }

    bool HasUnsavedChanges() const noexcept
    {
        return m_loaded && !(m_working == m_saved);
    }

    // Writes the working copy; false (with the status set) when it is invalid or cannot be written.
    bool Save();
    void Revert()
    {
        m_working = m_saved;
        m_status.clear();
    }

    void UpdateRecord(const AssetRecord& record, const ProjectPaths& paths);

    const std::string& GetStatus() const noexcept
    {
        return m_status;
    }

private:
    bool m_loaded = false;
    std::filesystem::path m_path;
    SubstanceData m_working;
    SubstanceData m_saved;
    std::string m_status;

    // MP3b: the studio view's emitter (Preview section): rate, radius and speed ranges, spread, the air's temperature, the spawn
    // temperature (Auto: 300 K above ignition for a burning substance, else the air's), pause and restart.
    void DrawPreviewControls();
    float PreviewSpawnTemperature() const;
    float m_previewRate = 200.0f;
    float m_previewRadiusMillimetres[2] = {1.0f, 2.0f};
    float m_previewSpeed[2] = {0.5f, 1.5f};
    float m_previewSpreadDegrees = 15.0f;
    float m_previewCrosswind = 1.0f;
    float m_previewAirCelsius = 20.0f;
    bool m_previewAutoSpawn = true;
    float m_previewSpawnCelsius = 20.0f;
    bool m_previewPaused = false;
    std::uint32_t m_previewRestartSerial = 0;
};
