#pragma once

#include "imgui.h"

struct EditorWorkspaceRect
{
    ImVec2 position{};
    ImVec2 size{};
};

// Owns layout only; scene rendering and input still use their existing coordinates.
class EditorWorkspace
{
public:
    void Update();

    // Asset editor tabs AE1: the tab strip sits under the menu bar and the panels below it.
    void SetTabStripHeight(float height) noexcept
    {
        m_tabStripHeight = height;
    }

    // An asset tab is active: its viewport and Details replace Hierarchy, the scene viewport and the Inspector (their
    // rectangles keep the level layout, so the level's render size does not change). The Asset Browser stays.
    void SetAssetMode(bool assetMode) noexcept
    {
        m_assetMode = assetMode;
    }

    bool IsAssetMode() const noexcept
    {
        return m_assetMode;
    }

    // Call inside a fixed panel's Begin/End scope, never from floating UI.
    static void KeepCurrentWindowBehindFloatingUI();

    bool IsSplitterDragging() const
    {
        return m_splitterDragging;
    }

    bool& HierarchyVisible()
    {
        return m_hierarchyVisible;
    }

    bool& InspectorVisible()
    {
        return m_inspectorVisible;
    }
    // Drawn this frame: visible, and no asset tab is in front of the level.
    bool HierarchyShown() const
    {
        return m_hierarchyVisible && !m_assetMode;
    }

    bool InspectorShown() const
    {
        return m_inspectorVisible && !m_assetMode;
    }

    bool& AssetBrowserVisible()
    {
        return m_assetBrowserVisible;
    }

    const EditorWorkspaceRect& GetWorkspace() const
    {
        return m_workspace;
    }
    const EditorWorkspaceRect& GetSceneViewport() const
    {
        return m_sceneViewport;
    }
    const EditorWorkspaceRect& GetHierarchy() const
    {
        return m_hierarchy;
    }

    const EditorWorkspaceRect& GetInspector() const
    {
        return m_inspector;
    }
    const EditorWorkspaceRect& GetAssetBrowser() const
    {
        return m_assetBrowser;
    }

    const EditorWorkspaceRect& GetTabStrip() const
    {
        return m_tabStrip;
    }

    const EditorWorkspaceRect& GetAssetViewport() const
    {
        return m_assetViewport;
    }

    const EditorWorkspaceRect& GetAssetDetails() const
    {
        return m_assetDetails;
    }

private:
    void Calculate();

    float m_hierarchyWidth = 240.0f;
    float m_inspectorWidth = 320.0f;
    float m_assetBrowserHeight = 260.0f;
    float m_detailsWidth = 400.0f;
    float m_tabStripHeight = 0.0f;

    bool m_hierarchyVisible = true;
    bool m_inspectorVisible = true;
    bool m_assetBrowserVisible = true;
    bool m_splitterDragging = false;
    bool m_assetMode = false;

    EditorWorkspaceRect m_workspace;
    EditorWorkspaceRect m_sceneViewport;
    EditorWorkspaceRect m_hierarchy;
    EditorWorkspaceRect m_inspector;
    EditorWorkspaceRect m_assetBrowser;
    EditorWorkspaceRect m_tabStrip;
    EditorWorkspaceRect m_assetViewport;
    EditorWorkspaceRect m_assetDetails;

    EditorWorkspaceRect m_hierarchySplitter;
    EditorWorkspaceRect m_verticalSplitter;
    EditorWorkspaceRect m_horizontalSplitter;
    EditorWorkspaceRect m_detailsSplitter;
};
