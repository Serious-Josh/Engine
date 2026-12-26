#pragma once

#include "AssetPreviewViewport.h"
#include "EditorWorkspace.h"
#include "assets/AssetRecord.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class MaterialDetailsPanel;
class MeshDetailsPanel;
class SubstanceEditorPanel;

// Asset editor tabs AE1/AE7: the tab strip under the menu bar. The first tab is the level (it cannot close); every other
// tab edits one asset (a material or a mesh). Any number of asset tabs may be open; opening an asset that already has a
// tab focuses it.
enum class AssetEditorTabKind
{
    Material,
    Mesh,
    // Matter MP0.
    Substance
};

struct AssetEditorTab
{
    AssetEditorTab(AssetEditorTabKind kind, AssetID id);
    ~AssetEditorTab();
    AssetEditorTab(const AssetEditorTab&) = delete;
    AssetEditorTab& operator=(const AssetEditorTab&) = delete;

    AssetEditorTabKind kind = AssetEditorTabKind::Material;
    AssetID id;
    std::filesystem::path projectRoot;
    // The file's stem, refreshed when the asset is renamed.
    std::string name;

    // Material tabs: the material's editing session, shared with the Inspector when it shows the same material.
    std::shared_ptr<MaterialDetailsPanel> material;
    // Mesh tabs.
    std::unique_ptr<MeshDetailsPanel> mesh;
    // Substance tabs (Matter MP0).
    std::unique_ptr<SubstanceEditorPanel> substance;

    AssetPreviewViewport viewport;
    // Set by the strip when the tab holds changes not yet saved (drawn as '*').
    bool unsaved = false;
};

class AssetEditorTabs
{
public:
    static constexpr int LevelTab = -1;

    // What the person did on the strip this frame.
    struct StripActions
    {
        std::optional<int> activate;
        std::optional<int> close;
    };

    // The strip's height: one row of tabs plus the accent line under it.
    static float GetStripHeight();

    StripActions DrawStrip(const EditorWorkspaceRect& rectangle, const std::string& levelName);

    int GetActive() const noexcept
    {
        return m_active;
    }

    bool IsLevelActive() const noexcept
    {
        return m_active == LevelTab;
    }

    void Activate(int index);

    // Ctrl+Tab / Ctrl+Shift+Tab: the next or previous tab, the level tab included, wrapping around.
    void Cycle(bool backwards);

    AssetEditorTab* GetActiveTab();

    std::vector<std::unique_ptr<AssetEditorTab>>& GetTabs() noexcept
    {
        return m_tabs;
    }

    const std::vector<std::unique_ptr<AssetEditorTab>>& GetTabs() const noexcept
    {
        return m_tabs;
    }

    // The tab editing this asset, or -1.
    int Find(AssetEditorTabKind kind, const std::filesystem::path& projectRoot, const AssetID& id) const;

    // Appends a tab and returns its index (it does not activate it).
    int Add(std::unique_ptr<AssetEditorTab> tab);

    // Removes the tab; the active tab moves to its left neighbour (the level tab after the first asset tab).
    std::unique_ptr<AssetEditorTab> Remove(int index);

private:
    std::vector<std::unique_ptr<AssetEditorTab>> m_tabs;
    int m_active = LevelTab;
    // Scroll offset when the tabs are wider than the strip.
    float m_scroll = 0.0f;
    int m_scrollToActive = LevelTab;
};
