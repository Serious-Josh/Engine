#pragma once

// Editor brush component (2026-12-21): the brush panel, laid out like a paint program's Brush panel. A "Brush Presets" button
// and a grid of preset thumbnails (size under each) along the top; the sections down the left, each with its switch; the
// selected section's controls on the right; a CPU-drawn stroke preview at the bottom. The brush's own sections come first
// (Brush Tip Shape, Scattering, Streaks, Build-up, Smoothing); a client tool adds its own (BrushPanelClient::sections).
// Presets are saved per client as JSON in the Editor settings folder. Above them, the Paint / Erase tool switch (2026-12-21):
// both tools share the tip, presets, size, hardness and spacing; the eraser has its own flow (Erase strength).

#include "Editor/Brush/BrushStroke.h"
#include "imgui.h"

#include <array>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Brush
{
    // A section a client tool adds to the panel (Channels, Object Lock, Erase for Accumulation Paint).
    struct ClientSection
    {
        std::string name;
        // The section's switch in the list; null for a section that is always on.
        bool* enabled = nullptr;
        std::function<void()> draw;
    };

    struct PanelClient
    {
        // The client's presets file name in the Editor settings folder (such as "AccumulationBrushPresets.json").
        std::string presetsFileName;
        std::vector<ClientSection> sections;
        // The client's part of a preset: saved with a user preset, restored when one is applied (built-in presets leave it).
        std::function<nlohmann::json()> savePreset;
        std::function<void(const nlohmann::json&)> applyPreset;
        // The colour the preview draws a full deposit in (over a pale grey wall).
        ImU32 inkColour = IM_COL32(60, 52, 44, 255);
        // Texture tips: the textures the Tip list offers after the built-in ones (label, reference), and the client's loader
        // for a reference (its image in the settings' channel, inverted when they say). Null: only the built-in tips.
        std::vector<std::pair<std::string, std::string>> tipTextures;
        std::function<std::shared_ptr<const TipImage>(const Settings&)> loadTip;
    };

    // What the panel keeps between frames: the selected section, the user's presets (read on first draw), the cached preview
    // and thumbnails, and the radius readout's time.
    struct PanelState
    {
        // The tool the client paints with (the switch above the presets; X switches it from the viewport).
        Tool tool = Tool::Paint;
        int section = 0;
        bool presetsLoaded = false;
        std::vector<Preset> userPresets;
        std::array<char, 64> newPresetName{};
        Settings previewSettings;
        Tool previewTool = Tool::Paint;
        ImU32 previewInk = 0;
        PreviewImage preview;
        std::vector<PreviewImage> thumbnails;
        std::string status;
        // When Alt + mouse wheel last changed the radius (ImGui time; negative: never).
        double radiusChangedAt = -1.0;
    };

    // The panel's body, inside the client's window.
    void DrawPanel(PanelState& state, Settings& settings, const PanelClient& client);

    // The settings' tip image: a built-in tip, else the client's loader's (null for the round tip, or one that cannot load).
    std::shared_ptr<const TipImage> ResolveTip(const Settings& settings, const PanelClient& client);

    // Alt + mouse wheel over the viewport: steps the radius; true when it changed (the readout shows for a moment).
    bool HandleRadiusWheel(PanelState& state, Settings& settings, bool viewportHovered);
    // The readout's text ("Radius 0.50 m") while it shows, else empty.
    std::string RadiusReadout(const PanelState& state, const Settings& settings);

    // Smoothing: the brush's screen position this frame, trailing `mouse` from `previous` when smoothing is on.
    ImVec2 SmoothCursor(const Settings& settings, ImVec2 previous, ImVec2 mouse);
}
