#pragma once

#include "assets/AssetRecord.h"
#include "assets/MaterialAssetData.h"
#include "assets/MaterialSavedRevision.h"
#include "Renderer/Preview/MaterialPreviewRequest.h"

#include "imgui.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class ProjectPaths;
class ProjectAssetRegistry;
class Renderer;
class EditorIcons;
class AssetAvailabilityCache;
enum class AssetAvailability;

// Open/closed state of the Details categories, shared by every material panel and kept in the Editor preferences.
struct MaterialDetailsCategoryState
{
    std::map<std::string, bool> open;

    bool operator==(const MaterialDetailsCategoryState&) const = default;
};

// Asset editor tabs AE3/AE4: one material's editing session and its Details panel. The session owns the material's ONE
// working copy: the Level tab's Inspector and the material's asset tab share the same session (a shared_ptr), so an edit
// in either shows in both and follows the same autosave (0.4 s idle), leave confirmation and external-conflict rules.
// Extracted from InspectorPanel; the persistence code (Save, conflict, revisions) is unchanged.
class MaterialDetailsPanel
{
public:
    enum class LeaveDecision
    {
        Pending,
        Proceed,
        Cancel
    };

    struct Services
    {
        const EditorIcons* icons = nullptr;
        AssetAvailabilityCache* availability = nullptr;
        Renderer* thumbnails = nullptr;
        // Shared by every panel (Editor-owned); null keeps a private default state.
        MaterialDetailsCategoryState* categories = nullptr;
    };

    MaterialDetailsPanel() = default;
    MaterialDetailsPanel(const MaterialDetailsPanel&) = delete;
    MaterialDetailsPanel& operator=(const MaterialDetailsPanel&) = delete;
    ~MaterialDetailsPanel();

    void SetServices(const Services& services);

    // Loads (or reloads, as Refresh does) the registered material from its file. On failure the panel is empty and
    // GetStatus() says why.
    bool Load(const AssetRecord& record, const ProjectPaths& paths, const ProjectAssetRegistry& registry);

    bool IsLoaded() const noexcept
    {
        return m_material.has_value();
    }

    const std::optional<AssetRecord>& GetRecord() const noexcept
    {
        return m_record;
    }

    const std::filesystem::path& GetProjectRoot() const noexcept
    {
        return m_projectRoot;
    }

    const std::string& GetStatus() const noexcept
    {
        return m_status;
    }

    // A rename keeps the AssetID: the session follows the record's new path.
    void UpdateRecordPath(const std::filesystem::path& relativePath);

    // The sticky header (name, type, path, save state, Revert, Locate, "..." menu), the property search and the
    // categories, filling the current window's remaining content region (the categories scroll in their own child).
    void Draw(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool protectedAction);

    // Called every frame for every live session, drawn or not: a settled edit is saved even while its tab is in the
    // background. Never while the left mouse button is down (a drag is still going).
    void Update(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool protectedAction);

    // The external-change conflict modal, opened after a save found the file changed outside the Editor.
    void DrawConflictPopup(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool protectedAction);

    bool HasUnsavedChanges() const;
    LeaveDecision DrawUnsavedConfirmation(const ProjectPaths& paths, const ProjectAssetRegistry& registry);
    void Revert();

    bool TakeRefreshRequest();
    bool TakeLocateRequest();
    // "Use 16-bit height" saves the height texture's import settings through the Inspector's Texture Import.
    std::optional<std::filesystem::path> TakeSixteenBitHeightRequest();
    void InvalidateHeightPrecision();

    std::optional<std::filesystem::path> TakeSavedMaterialSource();
    std::vector<MaterialSavedRevision> TakeSavedMaterialRevisions();
    std::vector<MaterialWorkingRevision> TakeWorkingMaterialRevisions(bool active);
    void ResetWorkingMaterialNotifications();

    // The material part of the preview request (no view parameters), rebuilt when the working copy changes.
    const std::optional<MaterialPreviewRequest>& GetPreviewRequest();
    // Asset editor stage 2: the working copy and the saved document, for the asset tab's Full view.
    const std::optional<MaterialAssetData>& GetWorkingMaterial() const noexcept
    {
        return m_material;
    }

    const std::string& GetSavedBytes() const noexcept
    {
        return m_savedBytes;
    }
    // Bumped by "Refresh textures" in the picker, so the preview re-reads texture files.
    unsigned int GetPreviewTextureRefresh() const noexcept
    {
        return m_previewTextureRefresh;
    }

    void DismissTexturePicker();

    // The asset tabs holding this session (the Inspector never counts). A session open in a tab is not lost when the
    // Inspector moves on, so the Inspector does not ask to leave it.
    void AddTabReference() noexcept
    {
        ++m_tabReferences;
    }

    void ReleaseTabReference() noexcept
    {
        if(m_tabReferences > 0)
        {
            --m_tabReferences;
        }
    }

    bool IsOpenInTab() const noexcept
    {
        return m_tabReferences > 0;
    }

    // Material features in use and texture count (the viewport's stats overlay).
    struct Summary
    {
        std::string features;
        unsigned int textures = 0;
    };
    Summary Summarize() const;

private:
#if defined(ENGINE_HAS_VERIFICATION)
    friend class MaterialLocateVerification;
    friend class AssetEditorTabsVerification;
    friend class EditorCpuVerification;
#endif
    enum class TextureSlot { BaseColor, Normal, Roughness, Metallic, ARM, AO, Height, Opacity, Emission, Subsurface,
        Layers, Specular, Anisotropy };

    enum class PersistenceState
    {
        Saved,
        Waiting,
        Saving,
        Failed
    };

    struct TexturePickerIdentity
    {
        AssetRecord material;
        std::filesystem::path project;
        TextureSlot slot;
        unsigned int generation = 0;
    };

    struct TextureThumbnailRequest
    {
        std::uint64_t ticket = 0;
        bool visible = false;
    };

    // The picker's folder contents: the child folders and the registered textures inside the canonical Textures folder.
    // Scanning canonicalizes every entry (tens of microseconds each), so a scan is kept until the folder, the Textures
    // directory or the texture choices change, or TexturePickerRescanInterval passes (changes made outside the Editor).
    struct TexturePickerListing
    {
        std::filesystem::path texturesDirectory;
        std::filesystem::path folder;
        std::uint64_t choicesGeneration = 0;
        std::chrono::steady_clock::time_point scannedAt{};

        bool texturesAvailable = false;
        bool readError = false;
        std::vector<std::filesystem::path> folders;
        // Indices into m_textureChoices, in its order.
        std::vector<std::size_t> textures;
    };

    // Close-range displacement: the material's height texture precision (the Geometry group's 8-bit warning), cached
    // per reference until a switch.
    struct HeightPrecision
    {
        std::string reference;
        std::uint64_t generation = 0;
        std::filesystem::path path;
        bool known = false;
        bool sixteenBit = false;
        bool sixteenBitSource = false;
    };

    class PropertyRows;

    static constexpr std::chrono::seconds TexturePickerRescanInterval{2};

    // Header, search and categories.
    void DrawHeader(const ProjectPaths& paths, const ProjectAssetRegistry& registry);
    void DrawCategories(const ProjectPaths& paths, const ProjectAssetRegistry& registry);
    void DetectChanges(const MaterialAssetData& before);

    // Categories (AE3 order). Each draws its rows through PropertyRows, so the search can test a category without
    // drawing it.
    void DrawBase(PropertyRows& rows);
    void DrawSpecular(PropertyRows& rows);
    void DrawNormalRelief(PropertyRows& rows, const ProjectPaths& paths, const ProjectAssetRegistry& registry);
    void DrawPackingMapping(PropertyRows& rows);
    void DrawLayers(PropertyRows& rows);
    void DrawSubsurface(PropertyRows& rows);
    void DrawOpacity(PropertyRows& rows);
    void DrawTransmission(PropertyRows& rows);
    void DrawEmission(PropertyRows& rows);
    void DrawEngine(PropertyRows& rows);
    void DrawDisplacementGeometry(PropertyRows& rows);
    std::string CategoryNote(std::string_view category) const;

    // A texture slot inline beside the value it drives: a small tile (the texture's thumbnail, or a dashed square when
    // empty) that opens the picker, and the texture's name when there is room.
    void DrawTextureSlot(TextureSlot slot, std::optional<std::string>& reference, float nameWidth);
    // False when the thumbnail is not ready (pending or failed; `error` says why when it failed).
    bool DrawTextureTileImage(const AssetRecord& texture, ImVec2 minimum, ImVec2 maximum, bool pickerTile,
        std::string* error = nullptr);
    void DrawTexturePicker(TextureSlot slot);
    void DrawTexturePickerContents(TextureSlot slot);
    void DrawTextureGrid(TextureSlot slot);
    bool DrawTextureTile(const AssetRecord& texture, float extent, bool selected);
    bool TexturePickerMatches(TextureSlot slot) const;
    std::optional<std::string>* GetTextureSlot(TextureSlot slot);
    bool ApplyTextureSelection(const AssetRecord* texture);
    void RefreshTextureChoices();
    void PruneTextureThumbnailRequests(std::map<std::string, TextureThumbnailRequest>& requests, bool all);
    const TexturePickerListing& GetTexturePickerListing();
    AssetAvailability ResolveAvailability(const AssetID& id);
    bool TextureSelectionValid() const;
    HeightPrecision QueryHeightPrecision(const std::string& reference);

    bool Save(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool overwriteConflict = false);
    bool WriteMaterial(const ProjectPaths& paths, const ProjectAssetRegistry& registry, bool overwriteConflict);
    void EndWorkingMaterial();
    bool& CategoryOpen(std::string_view category, bool defaultOpen);
    // True on the frame a feature (a category's or a layer's weight) turns on, and once for features in use at load.
    bool FeatureTurnedOn(std::string_view feature, bool inUse);

    Services m_services;
    MaterialDetailsCategoryState m_ownCategories;

    // The paths and registry of the frame being drawn; valid only inside Draw.
    const ProjectPaths* m_drawPaths = nullptr;
    const ProjectAssetRegistry* m_drawRegistry = nullptr;

    std::filesystem::path m_projectRoot;
    std::optional<AssetRecord> m_record;
    std::optional<MaterialAssetData> m_material;
    std::optional<MaterialAssetData> m_savedMaterial;
    std::string m_savedBytes;
    std::string m_conflictBytes;
    std::string m_status;

    PersistenceState m_persistenceState = PersistenceState::Saved;
    double m_lastPropertyChangeTime = 0.0;
    bool m_saveScheduled = false;
    bool m_leaveFlushAttempted = false;
    bool m_showConflictConfirmation = false;
    bool m_externalConflict = false;
    bool m_refreshRequested = false;
    bool m_locateRequested = false;
    std::optional<std::filesystem::path> m_sixteenBitHeightRequest;

    int m_tabReferences = 0;

    // Search; the features in use last frame (FeatureTurnedOn); the values at load (Revert).
    std::array<char, 96> m_search{};
    std::map<std::string, bool> m_featuresInUse;
    MaterialAssetData m_featureBaseline;

    std::optional<std::filesystem::path> m_savedThumbnailSource;
    std::vector<MaterialSavedRevision> m_savedMaterialRevisions;
    std::uint64_t m_saveSequence = 0;

    std::vector<MaterialWorkingRevision> m_workingMaterialRevisions;
    std::optional<MaterialAssetData> m_lastWorkingDraft;
    std::optional<MaterialAssetData> m_lastWorkingBaseline;
    std::uint64_t m_workingSequence = 0;
    std::uint64_t m_lastWorkingSaveSequence = 0;
    bool m_workingWasActive = false;

    std::optional<MaterialAssetData> m_previewDraft;
    std::optional<MaterialPreviewRequest> m_previewRequest;
    std::string m_previewIdentity;
    std::filesystem::path m_previewProject;
    std::uint64_t m_previewRevision = 0;
    unsigned int m_previewTextureRefresh = 0;

    // Popup identity changes on every material load, including Refresh.
    unsigned int m_texturePickerGeneration = 0;
    std::array<char, 128> m_textureSearch{};
    std::vector<AssetRecord> m_texturePickerRegistry;
    std::vector<AssetRecord> m_textureChoices;
    // Incremented whenever m_textureChoices is replaced or cleared, so listing indices never outlive it.
    std::uint64_t m_textureChoicesGeneration = 0;
    std::optional<TexturePickerListing> m_texturePickerListing;
    std::optional<TexturePickerIdentity> m_texturePicker;
    std::map<std::string, TextureThumbnailRequest> m_texturePickerRequests;
    std::map<std::string, TextureThumbnailRequest> m_inlineTileRequests;
    std::string m_texturePickerError;
    std::filesystem::path m_texturePickerFolder;
    bool m_refreshTextureChoices = true;
    bool m_texturePickerDrawn = false;

    HeightPrecision m_heightPrecision;
    std::uint64_t m_heightPrecisionGeneration = 1;

    // The Metal preset popup's complex IOR (n, k) input, kept between openings (copper by default).
    std::array<float, 3> m_metalComplexIorN{0.200f, 0.924f, 1.102f};
    std::array<float, 3> m_metalComplexIorK{3.912f, 2.452f, 2.142f};
};
