#pragma once

#include "assets/AcousticMaterial.h"

#include "Editor/AssetPicker.h"
#include "assets/AssetRecord.h"
#include "assets/MaterialSavedRevision.h"
#include "Scene/Transform.h"
#include "Scene/FileSceneRuntime.h"
#include "assets/MaterialAssetData.h"
#include "assets/TextureImportSettings.h"
#include "Renderer/Preview/MaterialPreviewRequest.h"
#include "AssetPreviewViewport.h"
#include "MaterialDetailsPanel.h"

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <chrono>

struct EditorWorkspaceRect;
class ProjectPaths;
class ProjectAssetRegistry;
class Renderer;
class EditorIcons;
class AssetAvailabilityCache;
enum class AssetAvailability;

struct SceneMaterialSlotInspectorView
{
    std::string id;
    std::string name;
    std::string materialName;
    std::string materialReference;

    bool explicitBinding = false;
    bool available = false;
};

struct SceneObjectInspectorView
{
    std::string name;

    Transform transform;

    std::string mesh;
    std::string material;

    std::optional<SceneObjectMetadata> metadata;
    std::string meshReference;
    std::vector<SceneMaterialSlotInspectorView> materialSlots;

    // Derived presentation snapshot only; absent for demos without authored references.
    std::optional<SceneMeshResidency> meshResidency;
    bool materialSlotMetadataAvailable = false;

    // Triangles of each level of detail, full detail first; empty without a mesh.
    std::vector<std::size_t> levelTriangles;
    // The level drawn in the last frame.
    std::size_t drawnLevel = 0;
};

class InspectorPanel
{
public:
    void SetIcons(const EditorIcons& icons) { m_icons = &icons; }

    // The Editor's availability cache for the labels and previews drawn every frame (not owned); null resolves every call.
    void SetAssetAvailability(AssetAvailabilityCache* cache) noexcept
    {
        m_assetAvailability = cache;
    }

    const std::optional<MaterialPreviewRequest>& GetPreviewRequest();
    std::optional<std::string> TakeMaterialLocateRequest();
    void SetMaterialLocateStatus(std::string status) { m_materialLocateStatus=std::move(status); }
    void Draw(
        const EditorWorkspaceRect& rectangle,
        const ProjectPaths& paths,
        const ProjectAssetRegistry& registry,
        const std::optional<MaterialPreviewImage>& preview,
        bool protectedAction = false);

    void DrawSceneObject(const EditorWorkspaceRect& rectangle, const SceneObjectInspectorView& object,
        const std::function<void()>& drawTransformControls,
        const ProjectPaths& paths, const ProjectAssetRegistry& registry,
        bool assignmentPending, const std::string& assignmentStatus,
        const std::function<void()>& drawComponentControls = {});
    struct SlotAssignmentRequest
    {
        SceneObjectMetadata selection;
        std::string slotID;
        std::optional<AssetID> materialID;
    };
    std::optional<SlotAssignmentRequest> TakeSlotAssignmentRequest();
    void OnSlotAssignmentCompleted(const SceneObjectMetadata& selection, const std::string& slotID,
        bool succeeded, const std::string& message);
    void DismissSceneMaterialPicker();
    void DismissTexturePicker();
    const std::string& GetSlotPickerStatus() const noexcept
    {
        return m_materialPickerStatus;
    }
    void ConfigureThumbnails(Renderer& renderer)
    {
        m_thumbnailRenderer = &renderer;
    }
    void ReleaseSceneObjectPreview();

    enum class LeaveDecision
    {
        Pending,
        Proceed,
        Cancel
    };

    // Unsaved Inspector edits that moving the Inspector on would lose: an acoustic material, or a visual material not
    // also open in an asset tab.
    bool HasUnsavedChanges() const;
    LeaveDecision DrawUnsavedConfirmation(
        const ProjectPaths& paths,
        const ProjectAssetRegistry& registry);
    bool TakeRefreshRequest();
    // Materials re-published by a Texture Import save (their textures' import settings changed).
    std::vector<MaterialSavedRevision> TakeSavedMaterialRevisions();

    // AE4: a visual material is edited through a MaterialDetailsPanel session. The provider returns the session of an
    // asset tab already editing the material (one working copy), or null for a fresh one.
    using MaterialSessionProvider = std::function<std::shared_ptr<MaterialDetailsPanel>(const AssetRecord&)>;
    void SetMaterialSessionProvider(MaterialSessionProvider provider)
    {
        m_materialSessionProvider = std::move(provider);
    }

    const std::shared_ptr<MaterialDetailsPanel>& GetMaterialSession() const noexcept
    {
        return m_materialSession;
    }

    // "Use 16-bit height" from a material session: saves the texture's import as R16 through Texture Import.
    bool SwitchHeightTo16Bit(const std::filesystem::path& texture, const ProjectPaths& paths,
        const ProjectAssetRegistry& registry);
    // additionalTextures: M-13 textures Ctrl-clicked alongside a selected texture (their import settings edit together).
    void LoadSelection(
        const std::filesystem::path& selection,
        const ProjectPaths& paths,
        const ProjectAssetRegistry& registry,
        const std::vector<std::filesystem::path>& additionalTextures = {});

private:
#if defined(ENGINE_HAS_VERIFICATION)
    friend class MaterialLocateVerification;
    friend class ScriptWorkflowVerification;
    friend class EditorCpuVerification;
#endif
    // M4: an Acoustic Material selected in the Asset Browser. Same autosave and leave rules as a visual material; m_record
    // holds its registration, and m_material stays empty, so no visual preview or texture logic runs.
    // M-13: the Texture Import section for one or more selected textures (InspectorPanelTextureImport.cpp). Edits stay
    // pending until Save; m_textureImportTouched marks the fields a Save writes (Compression, sRGB, Max size, Mipmaps,
    // Flip green), so untouched fields keep each texture's own value in a multi-selection.
    struct TextureImportTarget
    {
        AssetRecord record;
        std::filesystem::path path;
        TextureImportSettings saved;
        std::string settingsError;
        int sourceWidth = 0;
        int sourceHeight = 0;
        int sourceChannels = 0;
        bool editable = false; // PNG/JPG/TGA/BMP/PSD/GIF; DDS and HDR load as authored.
        std::vector<std::string> uses;
        std::vector<AssetID> usingMaterials;
    };
    std::vector<TextureImportTarget> m_textureImportTargets;
    std::vector<std::filesystem::path> m_textureImportSelection;
    TextureImportSettings m_textureImportEdit;
    std::array<bool, 5> m_textureImportTouched{};
    std::string m_textureImportStatus;
    void LoadTextureImportSelection(const std::vector<std::filesystem::path>& selection, const ProjectPaths& paths,
        const ProjectAssetRegistry& registry);
    void DrawTextureImport(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool protectedAction);
    bool SaveTextureImport(const ProjectPaths& paths, const ProjectAssetRegistry& registry);
    void RevertTextureImport();
    bool HasUnsavedTextureImport() const;

    std::optional<AcousticMaterialData> m_acousticMaterial;
    std::optional<AcousticMaterialData> m_savedAcousticMaterial;
    std::string m_savedAcousticBytes;
    void LoadAcousticSelection(const std::filesystem::path& selection, const ProjectPaths& paths, const ProjectAssetRegistry& registry);
    void DrawAcousticMaterial(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool protectedAction);
    bool SaveAcousticMaterial(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool overwriteConflict);
    void HandleMaterialLocateItem(std::string_view reference);
    std::optional<std::string> m_materialLocateRequest;
    std::string m_materialLocateStatus;
    Renderer* m_thumbnailRenderer = nullptr;
    std::filesystem::path m_meshThumbnailProject;
    std::string m_meshThumbnailReference;
    std::uint64_t m_meshThumbnailTicket = 0;
    std::chrono::steady_clock::time_point m_meshThumbnailValidation{};
    std::optional<D3D12_GPU_DESCRIPTOR_HANDLE> GetSceneMeshThumbnail(
        const ProjectPaths& paths, const ProjectAssetRegistry& registry, const std::string& reference);
    void DrawSceneAssetTiles(const SceneObjectInspectorView& object,
        const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool assignmentPending);
    std::optional<std::string> DrawCompactMaterialSlots(const SceneObjectInspectorView& object, bool interactive);
    void OpenSceneMaterialPicker(const SceneObjectInspectorView& object, const ProjectPaths& paths,
        const std::string& slotID);

    void DrawSceneMaterialPicker(
        const SceneObjectInspectorView& object,
        const ProjectPaths& paths,
        const ProjectAssetRegistry& registry,
        bool assignmentPending);
    bool MaterialPickerMatches(const SceneObjectInspectorView& object, const ProjectPaths& paths) const;
    void RequestSlotMaterial(const SceneObjectInspectorView& object, const ProjectPaths& paths,
        const ProjectAssetRegistry& registry, const std::optional<AssetID>& materialID);
    void DrawSlotMaterialGrid(const SceneObjectInspectorView& object, const SceneMaterialSlotInspectorView& slot,
        const ProjectPaths& paths, const ProjectAssetRegistry& registry);

    // Assets in any folder (D5): every registered material, flat, with search and narrow-to-folder.
    AssetPicker m_materialList;

    std::optional<SceneObjectMetadata> m_materialPickerObject;

    std::filesystem::path m_materialPickerProject;
    std::string m_materialPickerSlot;
    std::string m_materialPickerStatus;
    std::optional<SlotAssignmentRequest> m_slotAssignmentRequest;
    bool m_slotAssignmentPending = false;
    bool m_closeSlotPicker = false;

    std::vector<MaterialSavedRevision> m_savedMaterialRevisions;
    std::uint64_t m_saveSequence = 0;

    // The visual material being inspected (shared with its asset tab, if any) and this viewer's preview orientation.
    std::shared_ptr<MaterialDetailsPanel> m_materialSession;
    MaterialSessionProvider m_materialSessionProvider;
    AssetPreviewViewport m_previewViewport;

    bool Save(
        const ProjectPaths& paths,
        const ProjectAssetRegistry& registry,
        bool overwriteConflict = false);
    AssetAvailability ResolveAvailability(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const AssetID& id);

    void Revert();

    enum class PersistenceState
    {
        Saved,
        Waiting,
        Saving,
        Failed
    };

    PersistenceState m_persistenceState = PersistenceState::Saved;

    double m_lastPropertyChangeTime = 0.0;

    bool m_saveScheduled = false;
    bool m_leaveFlushAttempted = false;
    bool m_showConflictConfirmation = false;

    bool m_refreshRequested = false;
    bool m_externalConflict = false;

    AssetAvailabilityCache* m_assetAvailability = nullptr;
    const EditorIcons* m_icons = nullptr;

    std::filesystem::path m_projectRoot;

    std::optional<AssetRecord> m_record;

    std::string m_status = "No asset or scene object selected.";
};
