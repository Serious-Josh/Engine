#pragma once

#include "EditorWorkspace.h"
#include "EditorIcons.h"
#include "HierarchyTreePlanning.h"
#include <memory>
#include <functional>
#include <span>
#include "assets/PrimitiveMeshAssets.h"
#include "HierarchyDragPayload.h"
#include "Scene/LightComponent.h"
#include "Scene/SceneHierarchySnapshot.h"

struct SceneCreateChoice;

class SceneHierarchyPanel
{
public:
    // A Create menu pick (the Hierarchy's "+" or the viewport's Ctrl+right-click): sets the same request "+" sets.
    void QueueCreate(const SceneCreateChoice& choice);

    void SetIcons(const EditorIcons& icons)
    {
        m_icons = &icons;
    }
    std::optional<ScenePrimitive> TakePrimitiveRequest();

    // True once after the top-level "Empty Object" menu entry was chosen.
    bool TakeEmptyObjectRequest();
    // True once after the top-level "Camera" menu entry was chosen.
    bool TakeCameraObjectRequest();
    // The Light type once after a "Light" submenu entry was chosen.
    std::optional<LightType> TakeLightObjectRequest();
    // True once after "Steam Audio > Probe Volume" was chosen.
    bool TakeProbeVolumeObjectRequest();
    // Decal phase P0: "+ > Decal" arms the viewport placement tool.
    bool TakeDecalObjectRequest();
    bool IsFocused() const noexcept { return m_focused; }
    void BeginRename(const std::string& objectID, const std::string& name);
    void CancelRename();
    bool IsRenaming() const
    {
        return !m_renameObjectID.empty();
    }

    std::optional<std::string> TakeRenameCommit();
    std::optional<std::string> TakeContextRequest();
    std::optional<HierarchyReorderRequest> TakeReorderRequest();
    std::optional<HierarchyDropRequest> TakeDropRequest();
    using DropValidator = std::function<bool(const HierarchyDropRequest&, std::string&)>;

    // Observe even while hidden; Editor remains the sole selection owner.
    void ObserveSelection(const SceneHierarchySnapshot& snapshot, std::optional<size_t> selectedObject,
        std::uint64_t epoch, std::uint64_t sceneIdentity);
    // W5 refinement: Local Level rows carry an editing-mode toggle on their right. The query returns nullopt for other rows,
    // otherwise whether that Local is in Level Edit mode. A click is reported once through TakeLevelModeToggle.
    void SetLevelEditModeQuery(std::function<std::optional<bool>(std::string_view)> query)
    {
        m_levelEditModeQuery = std::move(query);
    }

    std::optional<std::string> TakeLevelModeToggle()
    {
        auto toggled = std::move(m_levelModeToggle);
        m_levelModeToggle.reset();
        return toggled;
    }

    // Identifies the snapshot later calls pass: the same non-zero generation promises unchanged contents, so the tree is kept
    // without comparing every entry. Zero (the default) compares every call.
    void SetSnapshotGeneration(std::uint64_t generation) noexcept
    {
        m_snapshotGeneration = generation;
    }

    // ECS phase 6 (6c): `snapshot` was patched in place (SceneHierarchySnapshot::lastPatch) from the snapshot this panel's tree
    // shows under `previousGeneration`: the tree takes its forest and the visible rows are patched the same way (removed rows
    // dropped, later positions shifted, appended roots added last), keeping collapse state, selection, rename and scroll. False
    // (nothing changed) when the panel does not hold that state; the next update then rebuilds. Debug (ECS check on): the
    // patched rows equal a whole rebuild.
    bool ApplySnapshotPatch(const SceneHierarchySnapshot& snapshot, std::uint64_t previousGeneration, std::uint64_t generation);

private:
    // ECS phase 8 (incremental reorder): a patch that moved one root (with its subtree rows) to another document position.
    bool ApplyRootMovePatch(const SceneHierarchySnapshot& snapshot, std::size_t from, std::size_t to, std::uint64_t generation);
    // The patched rows become the panel's (the new forest, generation and the Debug compare with a whole rebuild).
    void AdoptPatchedRows(const SceneHierarchySnapshot& snapshot, std::vector<HierarchyTreeRow> rows, std::uint64_t generation);

public:

    // Returns a click intent only; selection remains owned by Editor. `selectedObjects` is sorted (Editor speed P7: row tint
    // tests are binary searches).
    std::optional<std::size_t> Draw(const EditorWorkspaceRect& rectangle,
        const SceneHierarchySnapshot& snapshot, std::optional<std::size_t> selectedObject,
        std::uint64_t sceneIdentity, const std::string& error,
        const HierarchyDragIdentity& dragIdentity, bool allowReorder, bool allowCreation = false, std::span<const std::size_t> selectedObjects = {}, const DropValidator& validateDrop = {},
        const std::function<EditorIcon(const SceneHierarchyEntry&)>& iconForObject = {},
        // M8.3: a short warning drawn as an icon after the row's name, with its text in the row's tooltip; null for none.
        const std::function<const char*(std::string_view)>& warningForObject = {});

private:
    const EditorIcons* m_icons = nullptr;
    void DrawRenameInput();
    void DrawLevelModeToggle(const std::string& levelID, bool levelEdit, ImVec2 rowPosition);
    void DrawDropInteraction(const SceneHierarchyEntry* entry, const HierarchyDragIdentity& identity,
        const DropValidator& validateDrop);
    void UpdateTree(const SceneHierarchySnapshot& snapshot, std::uint64_t epoch, std::uint64_t sceneIdentity);
    void ExpandPendingSelection();
    void AutoScrollDrag(const HierarchyDragIdentity& identity, float listTop);
    static int ResizeRenameBuffer(ImGuiInputTextCallbackData* data);

    std::string m_renameObjectID;
    std::vector<char> m_renameBuffer;
    std::optional<std::string> m_renameCommit;
    std::optional<std::string> m_contextRequest;
    std::optional<HierarchyReorderRequest> m_reorderRequest;
    bool m_focusRename = false;
    bool m_focused = false;
    std::optional<ScenePrimitive> m_primitiveRequest;
    bool m_emptyObjectRequest = false;
    bool m_cameraObjectRequest = false;
    std::optional<LightType> m_lightObjectRequest;
    bool m_probeVolumeObjectRequest = false;
    bool m_decalObjectRequest = false;
    std::optional<HierarchyDropRequest> m_dropRequest;
    SceneHierarchySnapshot m_treeSnapshot;
    std::shared_ptr<const SceneHierarchy::Forest> m_tree = std::make_shared<const SceneHierarchy::Forest>();
    std::vector<HierarchyTreeRow> m_rows;
    std::unordered_set<std::string> m_collapsed;
    std::uint64_t m_expansionEpoch = 0;
    std::uint64_t m_expansionScene = 0; // ECS phase 9 (9h-2): a SceneIdentity (was the Scene's address).
    bool m_rowsDirty = true;
    std::uint64_t m_snapshotGeneration = 0;
    std::function<std::optional<bool>(std::string_view)> m_levelEditModeQuery;
    std::optional<std::string> m_levelModeToggle;
    std::uint64_t m_treeGeneration = 0;
    std::string m_observedSelectionID;
    // The last selection lookup (ObserveSelection scans every entry, twice a frame): its object id, valid while the retained
    // snapshot generation (non-zero), the selected object, the epoch and the scene are unchanged.
    struct SelectionLookup
    {
        std::uint64_t generation = 0;
        std::optional<std::size_t> selectedObject;
        std::uint64_t epoch = 0;
        std::uint64_t sceneIdentity = 0;
        std::string objectID;
    };
    SelectionLookup m_selectionLookup;
    std::string m_pendingRevealID;
    std::vector<char> m_dragBytes;
    std::string m_dropStatus;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class SceneHierarchyVerification;
    friend class CompositePlacementStress;
    std::unordered_map<std::string, std::pair<ImVec2, ImVec2>> m_verificationRows;
    std::pair<ImVec2, ImVec2> m_verificationRoot;
#endif
};
