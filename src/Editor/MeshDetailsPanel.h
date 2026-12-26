#pragma once

#include "Editor/MaterialDragPayload.h"
#include "Renderer/Preview/MaterialPreviewRenderer.h"
#include "Renderer/Preview/MaterialPreviewRequest.h"
#include "assets/AssetRecord.h"

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class ProjectPaths;
class ProjectAssetRegistry;
class MaterialDetailsPanel;

// Asset editor tabs AE6: a mesh tab's edited default materials, for Engine to write to the registry.
struct MeshDefaultMaterialsRequest
{
    std::filesystem::path project;
    AssetID mesh;
    std::vector<MeshDefaultMaterial> defaults;
};

// UV tiling per mesh (U2): a mesh tab's edited per-slot default UV transforms, for Engine to write to the registry.
struct MeshDefaultUVTransformsRequest
{
    std::filesystem::path project;
    AssetID mesh;
    std::vector<MeshSlotUVTransform> defaults;
};

// Asset editor tabs AE5/AE6: the mesh tab's Details panel. Sections: Info, Material slots (the mesh's default material
// per slot, saved at once), Import (the former Import Units dialog: Apply re-imports), Levels of detail and Wind.
class MeshDetailsPanel
{
public:
    // Validates a material dropped onto a slot (the Asset Browser's drag); returns its record or fills the error.
    using MaterialDropValidator = std::function<std::optional<AssetRecord>(const MaterialDragPayload&, std::string& error)>;

    bool Load(const AssetRecord& record, const ProjectPaths& paths, const ProjectAssetRegistry& registry, std::string& error);
    // The registry's current record (renames keep the AssetID; an applied import or saved defaults arrive here).
    void UpdateRecord(const AssetRecord& record);
    // Opens the Import section and scrolls to it (the Asset Browser's Import Units... item).
    void ShowImport() noexcept
    {
        m_scrollToImport = true;
    }

    void SetMaterialDropValidator(MaterialDropValidator validator)
    {
        m_validateMaterial = std::move(validator);
    }

    // `mesh` is the viewport's loaded mesh (levels, slots), or null while it loads.
    void Draw(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool protectedAction,
        const MaterialPreviewRenderer::InteractiveMeshInfo* mesh);

    // The request the tab's Fast view previews the mesh with: the selected slot's default material (P5-1), or the neutral grey.
    const std::optional<MaterialPreviewRequest>& GetPreviewRequest(const std::filesystem::path& projectRoot);

    // P5-1: the slot picked in the Material slots table (index in slot order) while its default material is loaded, else -1.
    int GetPreviewSlotIndex() const noexcept;

    MeshDetailsPanel();
    ~MeshDetailsPanel();

    // Import edits wait for Apply, and closing the tab drops them: nothing here blocks other Editor operations.
    bool HasUnsavedChanges() const noexcept
    {
        return false;
    }

    // An Import draft that differs from the saved settings (the tab shows '*').
    bool HasPendingDraft() const noexcept
    {
        return m_record && m_draft != m_record->meshImportUnits;
    }

    const std::optional<AssetRecord>& GetRecord() const noexcept
    {
        return m_record;
    }

    // Apply in the Import section: the settings to import with (the record is the one they were edited against).
    std::optional<MeshImportUnits> TakeImportRequest()
    {
        return std::exchange(m_importRequest, std::nullopt);
    }

    void OnImportCompleted(const std::string& error);
    std::optional<std::vector<MeshDefaultMaterial>> TakeDefaultMaterialsRequest()
    {
        return std::exchange(m_defaultsRequest, std::nullopt);
    }

    void OnDefaultMaterialsCompleted(const std::string& error);
    std::optional<std::vector<MeshSlotUVTransform>> TakeDefaultUVTransformsRequest()
    {
        return std::exchange(m_uvDefaultsRequest, std::nullopt);
    }

    void OnDefaultUVTransformsCompleted(const std::string& error);

private:
#if defined(ENGINE_HAS_VERIFICATION)
    friend class AssetEditorTabsVerification;
#endif
    std::optional<AssetRecord> m_record;
    MeshImportUnits m_draft;
    float m_manualScale = 1.0f;
    std::string m_sourceInfo;
    std::string m_status;
    bool m_scrollToImport = false;
    bool m_importPending = false;
    bool m_defaultsPending = false;
    std::optional<MeshImportUnits> m_importRequest;
    std::optional<std::vector<MeshDefaultMaterial>> m_defaultsRequest;
    // UV tiling per mesh (U2): the selected slot's Tiling/Offset as the fields show them (while a drag is under way it differs
    // from the record), and the defaults waiting to be saved.
    UVTransform m_uvDraft;
    std::string m_uvDraftSlot;
    bool m_uvEditing = false;
    bool m_uvDefaultsPending = false;
    std::optional<std::vector<MeshSlotUVTransform>> m_uvDefaultsRequest;
    MaterialDropValidator m_validateMaterial;
    std::optional<MaterialPreviewRequest> m_previewRequest;
    // P5-1: the selected slot (id and index), and its default material loaded for the Fast view.
    std::string m_selectedSlot;
    int m_selectedSlotIndex = -1;
    std::unique_ptr<MaterialDetailsPanel> m_slotMaterial;
    std::string m_slotMaterialReference;

    void LoadSelectedSlotMaterial(const ProjectPaths& paths, const ProjectAssetRegistry& registry);

    void DrawInfo(const MaterialPreviewRenderer::InteractiveMeshInfo* mesh);
    void DrawMaterialSlots(const ProjectAssetRegistry& registry, bool protectedAction,
        const MaterialPreviewRenderer::InteractiveMeshInfo* mesh);
    void DrawImport(bool protectedAction);
    void DrawLevels(const MaterialPreviewRenderer::InteractiveMeshInfo* mesh);
    void DrawWind(const MaterialPreviewRenderer::InteractiveMeshInfo* mesh);
    void SetDefault(const std::string& slot, const std::optional<std::string>& material);
    void DrawSlotUVDefault(bool busy);
    void SetUVDefault(const std::string& slot, const UVTransform& transform);
};
