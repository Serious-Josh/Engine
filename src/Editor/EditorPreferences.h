#pragma once

#include "Editor/ViewportGridSnap.h"
#include "Renderer/EditorViewMode.h"
#include "Project/PersonalSettingsFile.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

// Viewport settings the Editor already owns (G.1-G.3). The defaults are the Editor's own.
struct ViewportPreferences
{
    bool snapEnabled = false;
    float translationSnapInterval = ViewportGridSnap::kDefaultInterval;
    float rotationSnapIntervalDegrees = ViewportGridSnap::kDefaultRotationIntervalDegrees;
    bool gridVisible = true;
    // The scene view's Draw Mode dropdown (stored by name).
    EditorViewMode drawMode = EditorViewMode::Lit;

    bool operator==(const ViewportPreferences&) const = default;
};

// Physical sky S1: which Editor windows reopen at startup. The Level menu's windows; the other windows' visibility is not
// persisted yet.
struct EditorWindowPreferences
{
    bool skyWindowVisible = false;
    bool worldWindowVisible = false;

    bool operator==(const EditorWindowPreferences&) const = default;
};

// Hot reload: what a saved script change does while Game Play runs (Unity's "Script Changes While Playing").
enum class ScriptChangesWhilePlaying : std::uint8_t
{
    ReloadAndContinue,
    ApplyAfterStop,
    StopPlaying,
    Count
};

const char* ScriptChangesWhilePlayingName(ScriptChangesWhilePlaying mode);

struct ScriptPreferences
{
    ScriptChangesWhilePlaying changesWhilePlaying = ScriptChangesWhilePlaying::ReloadAndContinue;

    bool operator==(const ScriptPreferences&) const = default;
};

// Asset editor tabs AE7: the asset tabs open in each project (by project ID; "material" or "mesh" and the asset's
// reference), the tab that was active (0 is the level), and the Details panel's category open state (one for all
// materials).
struct AssetEditorTabPreference
{
    std::string type;
    std::string asset;

    bool operator==(const AssetEditorTabPreference&) const = default;
};

struct AssetEditorPreferences
{
    std::map<std::string, std::vector<AssetEditorTabPreference>> openTabs;
    std::map<std::string, int> activeTab;
    std::map<std::string, bool> detailsCategories;

    bool operator==(const AssetEditorPreferences&) const = default;
};

// A project the user opened, for the PR.6 Project Browser. The manifest path is absolute (this
// is personal, per-machine state); the project ID lets PR.6 recognise a relocated project.
struct RecentProject
{
    std::filesystem::path manifestPath;
    std::string projectID;
    std::string displayName;
    std::string lastOpenedUtc;

    bool operator==(const RecentProject&) const = default;
};

// Global personal Editor preferences: %LOCALAPPDATA%/Engine/Editor/Preferences.json.
// Never project configuration, never written to a manifest.
class EditorPreferences
{
public:
    static constexpr std::string_view kFormatName = "EngineEditorPreferences";
    static constexpr int kCurrentFormatVersion = 1;
    static constexpr std::size_t kMaximumRecentProjects = 10;

    struct LoadResult
    {
        PersonalSettingsFile::Status status = PersonalSettingsFile::Status::Missing;
        std::string message; // Malformed/unreadable details and per-field recoveries.
    };

    // Never fails: any problem yields defaults (per invalid field, or entirely) plus a status.
    static EditorPreferences Load(const std::filesystem::path& path, LoadResult& result);
    static EditorPreferences Parse(std::string_view text, LoadResult& result);

    // Known fields written over the retained document, so unknown members survive.
    std::string Serialize() const;

    const ViewportPreferences& GetViewport() const noexcept;
    void SetViewport(const ViewportPreferences& viewport);

    const EditorWindowPreferences& GetWindows() const noexcept;
    void SetWindows(const EditorWindowPreferences& windows);

    const ScriptPreferences& GetScripts() const noexcept;
    void SetScripts(const ScriptPreferences& scripts);

    const AssetEditorPreferences& GetAssetEditors() const noexcept;
    void SetAssetEditors(const AssetEditorPreferences& assetEditors);

    const std::vector<RecentProject>& GetRecentProjects() const noexcept;

    // Moves the project to the front, replacing any entry for the same manifest (Windows path
    // identity) and trimming to the maximum. Missing entries are never removed implicitly.
    void RecordRecentProject(RecentProject project);
    void RemoveRecentProject(const std::filesystem::path& manifest);

    // Same manifest file as Windows resolves it: canonical when it exists, otherwise the
    // normalized absolute path, compared ordinal case-insensitively.
    static bool SameManifest(const std::filesystem::path& left, const std::filesystem::path& right);

private:
    nlohmann::json m_document = nlohmann::json::object();
    ViewportPreferences m_viewport;
    EditorWindowPreferences m_windows;
    ScriptPreferences m_scripts;
    AssetEditorPreferences m_assetEditors;
    std::vector<RecentProject> m_recentProjects;
};
