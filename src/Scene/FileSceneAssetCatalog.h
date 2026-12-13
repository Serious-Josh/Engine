#pragma once

#include "assets/ProjectMeshPreparationService.h"

#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneObjectResolver.h"
#include "assets/AssetID.h"
#include "assets/MaterialAssetData.h"
#include "assets/ImportedMesh.h"
#include "assets/ModelImporter.h"
#include "assets/ProjectMeshCPUCache.h"
#include "Scene/MeshResidency.h"

#include "Renderer/Material.h"
#include "Renderer/Mesh.h"
#include "Renderer/Pipeline.h"
#include "Renderer/VertexLayout.h"
#include "Renderer/Texture.h"
#include "Renderer/ProjectTextureLoader.h"
#include "assets/ProjectTexturePreparationService.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <filesystem>
#include <functional>
#include <cstdint>
#include <optional>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <tuple>
#include <string_view>
#include <vector>
#include <chrono>
#include <thread>
#include <unordered_map>

class Scene;
struct PreparedScene;
class FileSceneRuntime;

class ResourceUploader;
class DescriptorHeap;
class Shader;
class Renderer;
class ProjectPaths;
class ProjectAssetRegistry;
namespace CookedScene { struct ArchiveScene; }

enum class SavedMaterialRevisionResult { Pending, Applied, Rejected };

// No borrowed resource pointers: a snapshot remains safe to retain after teardown.
// GPU indices are observations only; requery before using them for future updates.
struct RuntimeMaterialVersions
{
    struct Version
    {
        std::uint64_t version = 0; // 0: ordinary cache; 1+: fresh assignment versions
        unsigned int gpuIndex = 0;
        bool operator==(const Version&) const = default;
    };
    std::filesystem::path projectIdentity;

    AssetID assetID;

    std::uint64_t catalogIdentity = 0;
    std::uint64_t runtimeIdentity = 0; // supplied by the owning FileBackedDemoScene
    std::uint64_t structureRevision = 0;

    std::vector<Version> versions;
    bool Matches(const RuntimeMaterialVersions& current) const
    {
        return projectIdentity == current.projectIdentity && assetID == current.assetID &&
            catalogIdentity == current.catalogIdentity && runtimeIdentity == current.runtimeIdentity &&
            structureRevision == current.structureRevision && versions == current.versions;
    }
};

class FileSceneAssetCatalog final : public SceneAssetResolver
{
public:
    FileSceneAssetCatalog() = default;

    FileSceneAssetCatalog(const FileSceneAssetCatalog&) = delete;
    FileSceneAssetCatalog& operator=(const FileSceneAssetCatalog&) = delete;

    bool Initialize(
        ID3D12Device* device,
        ResourceUploader& uploader,
        DescriptorHeap& descriptorHeap,
        const Shader* vertexShader,
        const Shader* pixelShader);

    // Caller must release Renderer references and prove GPU/recording completion first.
    void Shutdown();

    // Configure after Initialize; Engine owns the registry and outlives this catalog.
    void SetArchiveScene(std::shared_ptr<const CookedScene::ArchiveScene> source);
    bool ValidateArchiveMesh(std::string_view reference, const CookedMeshSource::AssetEvidence* evidence,
        const CookedMesh::MetadataSnapshot* metadata, std::string* error) const;
    bool IsArchiveActivation() const noexcept { return bool(m_archiveScene); }
    const std::shared_ptr<const CookedScene::ArchiveScene>& ArchiveSource() const noexcept { return m_archiveScene; }
    void SetProjectAssets(const ProjectPaths& paths, const ProjectAssetRegistry& registry);
    // Threads: where project-relative sidecars (.strands) resolve.
    const std::filesystem::path& GetProjectRoot() const noexcept
    {
        return m_projectRoot;
    }
    void SetMeshCPUCache(ProjectMeshCPUCache* cache) noexcept { m_meshCPUCache = cache; }
    void SetTextureStreamingEnabled(bool enabled) noexcept { m_textureStreamingEnabled = enabled; }
    void BeginTextureStreaming();
    // Active scene only, on the Engine thread before command recording.
    // S0.8A: an update runs either the cheap phases (request issue, completion poll, upload state) for every texture, or
    // the expensive ones (upload queueing and material publication) in priority order within `expensiveBudget`
    // milliseconds; with a zero budget none run unless `forceExpensive` permits one. All runs both, as one complete update
    // (direct callers and diagnostics).
    enum class TextureStreamingPass
    {
        Cheap,
        Expensive,
        All,
    };
    void AdvanceTextureStreaming(ProjectTexturePreparationService& preparation, Renderer& renderer,
        std::uint64_t runtimeIdentity, const Scene& scene,
        const std::function<bool(const AssetID&, const MaterialAssetData&)>& mayPublish,
        TextureStreamingPass pass = TextureStreamingPass::All, double expensiveBudget = 2.0, bool forceExpensive = true);
    // The last expensive pass advanced a texture.
    bool TextureStreamingExpensiveAdvanced() const noexcept { return m_streamingExpensiveAdvanced; }
    void CancelTextureStreaming();
    // Every streamed texture is resident, failed or superseded, so no further material
    // publication is coming (the condition the settled-residency report uses).
    bool IsTextureStreamingSettled() const;
    // S0.5 diagnostics: some material that streams textures has all of them resident (observational; the material is not
    // matched to a resident mesh).
    bool HasFullyStreamedMaterial() const;
    // S0.8A diagnostics: some resident mesh object in `scene` is drawn only with materials whose streamed textures are all
    // resident, and at least one of its materials streams a texture (the material is matched to the object).
    bool HasFullyTexturedResidentMesh(const Scene& scene) const;
    const std::string& GetLastMaterialError() const noexcept
    {
        return m_materialError;
    }

    enum class MeshReferenceKind { RegisteredAsset, Builtin, UnknownBuiltin, Invalid };
    // A generated reference ("generated:" and 16 hex digits, IsGeneratedMeshReference) classifies as Builtin: like the built-in
    // primitives it names catalog-owned, immutable geometry with no source file, alive until Shutdown.
    static MeshReferenceKind ClassifyMeshReference(std::string_view reference);
    static bool IsGeneratedMeshReference(std::string_view reference) noexcept;

    // Threads (design 5.1): registers catalog-owned generated geometry (a thread cell) and returns its reference, the content hash
    // of its vertices, indices and metadata, so equal geometry (an undo, an unchanged cell regenerated) reuses the mesh it already
    // has. The residency paths treat it as a built-in. Main thread, outside recording (the upload is synchronous). None, with
    // `error`, for invalid geometry or in an archive catalog (cooked builds bake thread cells into cooked meshes instead).
    // `widening` (four floats per vertex, Threads::CellMesh::widening) gives the mesh its minimum-width buffer and marks it a
    // Thread Set cell; it follows from the vertices, so it isn't part of the hash.
    std::optional<std::string> RegisterGeneratedMesh(ImportedMesh geometry, std::string* error = nullptr,
        const std::vector<float>& widening = {});

    // H2 (load hitches): RegisterGeneratedMesh in two halves. PrepareGeneratedMesh does everything that follows from the
    // geometry alone (validation, the reference hash, silhouette edges, the wind trunk): CPU only and thread-safe, so Thread
    // Set generation runs it on its worker. RegisterPreparedGeneratedMesh then only creates and uploads (main thread, as
    // RegisterGeneratedMesh), and gives exactly the mesh and reference RegisterGeneratedMesh gives for the same geometry.
    struct PreparedGeneratedMesh
    {
        ImportedMesh geometry;
        std::vector<float> widening;
        // Empty when the geometry is invalid (`error` says why).
        std::string reference;
        std::string error;
        std::vector<std::uint32_t> silhouetteEdges;
        Mesh::WindTrunk windTrunk;
    };
    static PreparedGeneratedMesh PrepareGeneratedMesh(ImportedMesh geometry, std::vector<float> widening, const VertexLayout& layout);
    std::optional<std::string> RegisterPreparedGeneratedMesh(PreparedGeneratedMesh prepared, std::string* error = nullptr);
    // The layout generated meshes are made with (fixed once the catalog is initialized).
    const VertexLayout& GetVertexLayout() const noexcept
    {
        return m_vertexLayout;
    }
    std::size_t GetGeneratedMeshCount() const noexcept
    {
        return m_generatedMeshes.size();
    }

    // Synchronous loading outside active recording. Borrows remain stable until Shutdown.
    // Changed source content requires a scene reload; live geometry is never replaced.
    Mesh* ResolveMesh(std::string_view reference) override;
    // Editor mutation only: reuses upload-complete catalog geometry, never imports.
    bool PrepareEditorObject(const SceneObjectDocument& authored, ResolvedSceneObject& object,
        std::string* errorMessage);
    Mesh* FindRetainedMesh(std::string_view reference);
    const MeshMetadata* FindRetainedSlotMetadata(std::string_view reference) const;

    Material* FindRetainedMaterial(std::string_view reference);
    // Existing renderer identity only; includes retained Inspector assignment versions.
    // Never resolves files, uploads resources, or admits a new table entry.
    Material* FindPublishedMaterial(std::string_view reference, const Renderer& renderer);
    bool ValidateEditorBindings(const SceneDocument& document, PreparedScene& prepared,
        std::string* errorMessage);
    // Main-thread only, outside renderer recording. Revalidates source then
    // synchronously uploads immutable worker buffers; never imports FBX.
    // S0.8B: with `deferredUploads`, the geometry's GPU copies are queued with the Renderer instead of uploaded
    // synchronously; the mesh stays unpublished (FindRetainedMesh and residency candidates ignore it) until
    // PollMeshUploads observes their submission. Without it, or when the Renderer's queue is full, as before.
    // H1: `staging`, when given, is an upload-heap buffer of `stagingCapacity` bytes created off the main thread for this
    // geometry's deferred copies (used when it holds them all; otherwise the batch creates its own as before).
    Mesh* ResolvePreparedMesh(std::string_view reference,
        const ProjectMeshPreparationService::Completion& completion, std::string* errorMessage,
        Renderer* deferredUploads = nullptr, Microsoft::WRL::ComPtr<ID3D12Resource> staging = {}, std::size_t stagingCapacity = 0);
    void PollMeshUploads(Renderer& renderer);
    bool IsMeshUploadPending(std::string_view reference) const;
    // H1: the GPU bytes CreateProjectMesh uploads for `geometry` (every buffer of every level), as the deferred queue counts them.
    std::size_t EstimateGeometryUploadBytes(const ImportedMesh& geometry) const;
    struct CookedPreparationResult
    {
        ProjectMeshPreparationService::Status status = ProjectMeshPreparationService::Status::Invalid;
        enum class Failure { None, Completion, Metadata, Binding, GPU };
        Failure failure = Failure::None;
        std::string error;
        Mesh* mesh = nullptr; // Catalog borrow, only on successful GPU preparation.
        std::optional<MeshResidencyCandidate> candidate;
        std::shared_ptr<const CookedMeshResidencyEvidence> evidence;
    };
    // Explicit development selection only; never called by ordinary mesh lookup.
    // Owner thread, outside recording. Uses the existing synchronous uploader.
    CookedPreparationResult ResolvePreparedCookedMesh(std::string_view reference,
        const ProjectMeshPreparationService::Completion& completion, const ProjectMeshPreparationService& preparation,
        const Renderer& renderer, const FileSceneRuntime& runtime);
    CookedPreparationResult RetainPreparedCookedMetadata(std::string_view reference,
        const ProjectMeshPreparationService::Completion& completion, const ProjectMeshPreparationService& preparation);
    // Existing upload-complete project mesh only; never imports or uploads.
    std::optional<MeshResidencyCandidate> DescribeMeshResidencyCandidate(std::string_view reference,
        const Mesh& mesh, std::string* errorMessage = nullptr) const;
    MeshResidencySourceLock ValidateMeshResidencyCandidate(const MeshResidencyCandidate& candidate,
        std::string_view reference, std::string* errorMessage = nullptr) const;
    // Validation only: never loads material files/textures or submits GPU work.
    bool ValidateRetainedResidencyMaterial(std::string_view reference, const Material* material,
        std::string* errorMessage = nullptr) const;
    Material* ResolveResidencyMaterial(std::string_view reference, Material* retained,
        std::string* errorMessage = nullptr);
    // Reference/type/canonical containment checks only. Does not hash, import,
    // consult the CPU mesh cache, or allocate a project GPU mesh.
    bool ValidateMetadataMeshReference(std::string_view reference, std::string* errorMessage) const;
    bool ValidateMetadataMaterialReference(std::string_view reference, std::string* errorMessage) const;

    // One synchronous validation pass on the constructing thread. While open, equal
    // material references are validated once and an FBX source digest is computed
    // once per resolved path; the pass holds a share-read pin on that path, taken
    // before the digest, so the file cannot change while its digest is reused.
    // Nothing survives the scope: the next pass validates against disk again.
    class ValidationPass
    {
    public:
        explicit ValidationPass(const FileSceneAssetCatalog& catalog);
        ~ValidationPass();
        ValidationPass(const ValidationPass&) = delete;
        ValidationPass& operator=(const ValidationPass&) = delete;

    private:
        const FileSceneAssetCatalog& m_catalog;
        bool m_outermost = false;
    };
    // Requires the existing fallback-texture policy, so metadata preparation cannot
    // accidentally enter synchronous texture decode/upload through a direct caller.
    Material* ResolveMetadataMaterial(std::string_view reference);
    const std::string& GetLastMeshError() const noexcept
    {
        return m_meshError;
    }

    // Registered meshes and builtins. CPU geometry shares the catalog borrow lifetime.
    const ImportedMesh* GetMeshGeometry(const Mesh& mesh) const noexcept;
    Material* ResolveMaterial(std::string_view reference) override;
    // Call outside active recording. Saved content and fresh dependency resources;
    // never changes existing Material objects. Uploads use the checked synchronous uploader.
    // Completed versions remain owned until checked catalog Shutdown (maximum 64 per scene).
    Material* ResolveFreshMaterial(std::string_view reference);

    // Returns a catalog borrow for material attachment. Live revision publication may
    // retire unused wrappers; never retain this raw pointer across that boundary.
    // Texture::Dependency retains GPU allocation/descriptors, not the wrapper itself.
    // Callers may record transitions but must not replace or free its resource/descriptors.
    // Loading is synchronous and must occur outside active command recording.
    // The caller must transition COPY_DEST to the required shader-read state before use.
    Texture* ResolveTexture(
        std::string_view reference,
        ProjectTextureInterpretation interpretation,
        const ProjectPaths& paths,
        const ProjectAssetRegistry& registry,
        std::string* errorMessage = nullptr);

    std::vector<Material*> GetMaterials();
    bool OwnsMaterial(const Material& material) const noexcept;
    std::optional<RuntimeMaterialVersions> GetMaterialVersions(
        const std::filesystem::path& canonicalProject, const AssetID& id,
        std::string* errorMessage = nullptr) const;

    // Main-thread pre-recording transaction. Publisher must reject without mutation or
    // accept the complete table; no fallible work follows acceptance. No GPU assets change.
    bool PublishSavedMaterialParameters(const RuntimeMaterialVersions& expected, const MaterialAssetData& data,
        std::vector<GPUMaterial> table, const std::function<bool(const std::vector<GPUMaterial>&)>& publisher,
        std::string* errorMessage);

    SavedMaterialRevisionResult AdvanceSavedMaterialRevision(const RuntimeMaterialVersions& expected,
        const MaterialAssetData& data, const std::string& sourceIdentity, Renderer& renderer,
        const std::function<bool()>& sourceStillCurrent, std::string& error);
    void CancelSavedMaterialRevision();
    // null parameters restores this catalog's last successfully published saved values.
    bool PublishWorkingMaterialParameters(const RuntimeMaterialVersions& expected,
        const std::optional<MaterialAssetData>& parameters, Renderer& renderer, std::string& error);

    // Memory expansion phase C: per-level asset references and the warm cache (World streaming design §7.1-7.2).
    //
    // Each loaded level of a World holds one reference per mesh and material reference its objects name (the counts of
    // FileSceneRuntime::CountLevelReferences; a material's textures live as long as the material). Row 0 is the World's
    // own content. A runtime spawn uses its level's assets, and anything a render slot binds is never released whatever
    // the counts say, so World content, spawns and Editor assignments keep their assets. An asset whose last level
    // reference goes is not freed: it joins the warm cache, an LRU list bounded by the budget service's warm cache
    // category (it shrinks to nothing first under memory pressure). A level that comes back before eviction binds the same
    // GPU mesh, material and BLAS again: no IO, no upload (a warm cache hit). Eviction frees the mesh's buffers and the
    // material's table slot and textures only once no render slot, ray tracing membership, BLAS registry entry, wind pose
    // or displacement entry names them; the memory returns to Engine's heaps as ranges after the frames that last used it
    // (TextureMemoryAllocator, DescriptorHeap and material slot retirement), never to the OS.
    //
    // SetLevelReferences replaces a level's references (commit, World open); ReleaseLevelReferences drops them (unload).
    // AdvanceWarmCache runs once per frame on the Engine thread before recording; `quiescent`: no level commit, unload or
    // staged load is in progress, so nothing is about to bind an asset the sweep sees unbound.
    void SetLevelReferences(std::size_t levelRow, const std::map<std::string, std::uint32_t>& meshes,
        const std::map<std::string, std::uint32_t>& materials);
    void ReleaseLevelReferences(std::size_t levelRow);
    bool HasLevelReferences() const noexcept
    {
        return !m_levelReferences.empty();
    }
    bool HasLevelReferences(std::size_t levelRow) const noexcept
    {
        return m_levelReferences.contains(levelRow);
    }
    std::vector<std::size_t> GetReferencedLevelRows() const
    {
        std::vector<std::size_t> rows;

        for(const auto& [row, references] : m_levelReferences)
        {
            rows.push_back(row);
        }

        return rows;
    }
    void AdvanceWarmCache(Renderer& renderer, const Scene& scene, bool quiescent);
    struct WarmCacheStatistics
    {
        std::size_t levels = 0;
        std::size_t meshes = 0;
        std::size_t materials = 0;
        std::uint64_t bytes = 0;
        std::uint64_t limitBytes = 0;
        std::uint64_t entered = 0;
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t evictions = 0;
        std::uint64_t evictedBytes = 0;
        // Entries over the limit that renderer state still names (they go once it lets them).
        std::size_t blocked = 0;
    };
    const WarmCacheStatistics& GetWarmCacheStatistics() const noexcept
    {
        return m_warmStatistics;
    }

    bool IsInitialized() const noexcept
    {
        return m_initialized;
    }

private:
    friend class RayTracingRecordingDiagnostic;
    friend class SceneMaterialBindingPublication;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class PrimitiveCreationVerification;
    friend class SceneHierarchyVerification;
    friend class MemoryRegistryVerification;
#endif
    friend struct MaterialAdmissionState;
    friend class Renderer;
    std::map<std::string, std::string> m_admittedMaterialDigests;
    // Uploads the geometry's coarser levels of detail into `mesh`.
    bool CreateMeshLevels(const ImportedMesh& geometry, Mesh& mesh);
    // Close-range displacement: hands `mesh` the CPU geometry its displaced triangle records are built from, kept alive by
    // `owner` (null when the catalog itself owns `geometry`).
    static void SetDisplacementSource(Mesh& mesh, const ImportedMesh& geometry, std::shared_ptr<const void> owner);
    Mesh* CreateProjectMesh(const ProjectMeshCPUCache::Key& key,
        std::shared_ptr<const ImportedMesh> geometry,
        std::shared_ptr<const CookedMeshResidencyEvidence> cooked = {}, Renderer* deferredUploads = nullptr,
        Microsoft::WRL::ComPtr<ID3D12Resource> staging = {}, std::size_t stagingCapacity = 0);
    struct MeshAsset
    {
        std::shared_ptr<const ImportedMesh> geometry;
        std::shared_ptr<const CookedMeshResidencyEvidence> cooked;

        Mesh mesh;

        bool published = false;
        // S0.8B: the Renderer ticket of the geometry copies while unpublished.
        std::uint64_t uploadTicket = 0;
        ~MeshAsset();
    };

    // Path is intentionally absent: a rename with unchanged bytes preserves the borrow.
    using MeshCacheKey = ProjectMeshCPUCache::Key;
    static constexpr std::uint32_t kMeshImportRevision = ModelImporter::kImportRevision;
    std::map<MeshCacheKey, std::unique_ptr<MeshAsset>> m_projectMeshes;
    std::map<MeshCacheKey, std::shared_ptr<const CookedMeshResidencyEvidence>> m_cookedMetadata;

    ProjectMeshCPUCache* m_meshCPUCache = nullptr; // Engine-owned; CPU-only, outlives catalogs.

    std::string m_meshError;

    std::optional<RuntimeMaterialVersions> GetOwnedMaterialVersions(const std::filesystem::path& canonicalProject,
        const AssetID& id, bool requireRegistration, std::string* errorMessage) const;
    struct TextureSource
    {
        std::filesystem::path path;

        std::uintmax_t size = 0;

        std::filesystem::file_time_type modified;

        std::string digest;

        // M-13: key of the effective import settings for this use (TextureImport::KeyFor). A settings Save changes it,
        // so a texture prepared with the old settings is never reused.
        std::uint64_t importKey = 0;
        bool operator==(const TextureSource&) const = default;
    };
    static TextureSource InspectTextureSource(const std::filesystem::path& path, ProjectTextureInterpretation interpretation);
    struct MaterialVersion
    {
        Material material;

        MaterialAssetData source;

        std::map<std::pair<std::string, ProjectTextureInterpretation>, TextureSource> textureSources;

        std::filesystem::path projectIdentity;

        std::optional<AssetID> assetID;

        std::map<std::pair<std::string, ProjectTextureInterpretation>, Texture> textures;

        bool published = false;
        ~MaterialVersion();
        void ReleaseTextures();
    };
    struct LiveTexture
    {
        std::string assetID;

        ProjectTextureInterpretation interpretation = ProjectTextureInterpretation::LinearData;

        TextureSource source;

        Texture texture;
        ~LiveTexture()
        {
            texture.Shutdown();
        }
    };
    struct RevisionDependency
    {
        std::string assetID;

        ProjectTextureInterpretation interpretation;

        TextureSource source;

        Texture* reused = nullptr; // Internal catalog borrow, validated before each publication.

        std::optional<PreparedProjectTexture> prepared;

        std::uint64_t ticket = 0;

        std::unique_ptr<LiveTexture> uploaded;
    };
    struct SavedRevisionJob
    {
        RuntimeMaterialVersions expected;

        MaterialAssetData data;

        std::string sourceIdentity;

        Renderer* renderer = nullptr; // Engine-owned; outlives catalog teardown.

        std::vector<RevisionDependency> dependencies;

        // One per CookedSurface::TextureSlotCount slot (base colour .. opacity, emission, subsurface, layers,
        // specular, anisotropy); -1 denotes an empty slot.
        std::array<int, 13> slots{};
    };
    std::optional<SavedRevisionJob> m_savedRevisionJob;

    std::vector<std::unique_ptr<LiveTexture>> m_liveTextures;
    Texture* FindReusableTexture(const std::string& id, ProjectTextureInterpretation interpretation,
        const TextureSource& source);
    void PruneUnusedTextures(const std::vector<Texture*>& used);
    std::uint64_t m_catalogIdentity = 0;
    static constexpr size_t kMaterialVersionCapacity = 64;
    std::vector<std::unique_ptr<MaterialVersion>> m_materialVersions;
    Material* ResolveMaterialVersion(std::string_view reference, bool fresh);
    std::shared_ptr<const CookedScene::ArchiveScene> m_archiveScene;
    std::filesystem::path m_projectRoot;
    const ProjectAssetRegistry* m_registry = nullptr;
    std::string m_materialError;

    using MaterialCacheKey = std::pair<std::filesystem::path, std::string>;

    std::map<MaterialCacheKey, Material> m_projectMaterials;

    std::map<MaterialCacheKey, MaterialAssetData> m_materialSources;
    // ECS phase 6 (6f): the last successful on-disk validation of each material reference with the file's size and write time
    // then. A later validation of an unchanged file (same resolved path, size and write time) reuses it instead of reading and
    // reserializing the file; a residency publication's boundary then costs a stat per proposal material.
    struct MaterialDiskStamp
    {
        std::filesystem::path path;
        std::uintmax_t size = 0;
        std::filesystem::file_time_type writeTime{};
        // ECS phase 9 (9e-0): the resolution's inputs (the registry and its revision, the project root): while they are
        // unchanged an unchanged file is checked without resolving it again.
        const ProjectAssetRegistry* registry = nullptr;
        std::uint64_t registryRevision = 0;
        std::filesystem::path projectRoot;
    };
    mutable std::map<std::string, MaterialDiskStamp, std::less<>> m_materialDiskStamps;

    struct ValidationPassState
    {
        struct MaterialResult
        {
            bool valid = false;
            std::string error;
        };

        struct PinnedSource
        {
            MeshResidencySourceLock pin; // Acquired before the digest was computed.
            std::string digest;
        };

        // S0.7A: the canonical project root and resolved source path of an authored FBX reference, computed once per
        // pass. The pass is one read-only operation on the Engine thread, so the registry cannot change during it, and the
        // pass pin excludes writers and deleters of the resolved file (and so renames of its directories).
        struct ResolvedSource
        {
            std::filesystem::path project;
            std::filesystem::path path;
        };

        std::thread::id owner;
        std::unordered_map<std::string, MaterialResult> materials; // Exact authored reference.
        // H1: ResolveMetadataMaterial's answer per exact authored reference (the material, or the error it set). Each
        // pass resolves a reference once; the next pass (the commit's re-verification) resolves it from disk again.
        struct ResolvedMaterial
        {
            Material* material = nullptr;
            std::string error;
        };
        std::unordered_map<std::string, ResolvedMaterial> resolvedMaterials;
        std::map<std::filesystem::path, PinnedSource> sources; // Resolved FBX path.
        std::unordered_map<std::string, ResolvedSource> resolutions; // Exact authored reference.
        // S0.7B: the canonical project root, resolved once per pass (the project directory cannot be replaced during one
        // read-only Engine-thread operation).
        std::optional<std::filesystem::path> canonicalProject;
    };

    mutable std::optional<ValidationPassState> m_validationPass;
    // ECS phase 9 (9e-0): what a pass's first use of a project mesh source found, kept across passes: its resolution (while the
    // registry's revision and the project root are unchanged) and its content digest (while the locked file is the same file:
    // volume, file index, size and last write time). A pass still locks the file; only the resolution and the digest are reused.
    struct SourceCacheEntry
    {
        const ProjectAssetRegistry* registry = nullptr;
        std::uint64_t registryRevision = 0;
        std::filesystem::path projectRoot;
        std::filesystem::path project;
        std::filesystem::path path;
        std::uint64_t volume = 0;
        std::uint64_t fileIndex = 0;
        std::uint64_t size = 0;
        std::uint64_t writeTime = 0;
        std::string digest;
    };
    mutable std::unordered_map<std::string, SourceCacheEntry> m_sourceCache;
    ValidationPassState* ActiveValidationPass() const noexcept;
    // std::filesystem::canonical(m_projectRoot), cached by the active validation pass when there is one.
    std::filesystem::path CanonicalProjectRoot() const;
    bool ValidateMetadataMaterialReferenceOnDisk(std::string_view reference, std::string* errorMessage) const;

    // Ordinary material binding revisions change only on saved texture publication.
    std::map<MaterialCacheKey, std::uint64_t> m_materialBindingRevisions;

    using TextureCacheKey = std::tuple<std::filesystem::path, std::string, ProjectTextureInterpretation>;

    struct StreamingBinding
    {
        MaterialCacheKey material;
        size_t slot = 0;
        std::uint64_t revision = 0;
    };
    struct StreamingTexture
    {
        enum class Phase { Requested, Preparing, CPUReady, Uploading, Ready, Resident, Failed, Superseded };
        Phase phase = Phase::Requested;

        std::vector<StreamingBinding> bindings;

        std::optional<ProjectTexturePreparationService::Completion> completion;

        std::unique_ptr<LiveTexture> uploaded;

        std::uint64_t cpuTicket = 0;
        std::uint64_t gpuTicket = 0;

        std::chrono::steady_clock::time_point retryAfter;
        // S0.8A: service priority, in first-queued order (materials queue their textures together, in scene order).
        std::uint64_t sequence = 0;
    };
    struct StreamingStatistics
    {
        size_t submitted = 0;
        size_t deduplicated = 0;
        size_t deferred = 0;
        size_t cpuCompleted = 0;
        size_t cpuFailed = 0;
        size_t gpuCompleted = 0;
        size_t failed = 0;
        size_t publications = 0;
        size_t diagnostics = 0;
    };
    // Memory expansion phase C: the number of textures streaming may track is driven by the budget service: the Textures
    // category's budget over an estimate per texture, never below the old fixed capacity (kStreamingTextureCapacity) or
    // above kStreamingTextureCapacityMaximum; while memory is under pressure no new texture is admitted beyond what is
    // already tracked (the fixed capacity still is). Without a DXGI budget: the fixed capacity.
    static constexpr size_t kStreamingTextureCapacity = 256;
    static constexpr size_t kStreamingTextureCapacityMaximum = 4096;
    static constexpr std::uint64_t kStreamingTextureBytesEstimate = 4ull << 20;
    size_t StreamingTextureCapacity() const;
    std::map<TextureCacheKey, StreamingTexture> m_streamingTextures;
    StreamingStatistics m_streamingStatistics;

    std::chrono::steady_clock::time_point m_streamingActivated;

    ProjectTexturePreparationService* m_texturePreparation = nullptr;
    Renderer* m_textureRenderer = nullptr;

    std::uint64_t m_streamingRuntime = 0;
    std::uint64_t m_streamingTable = 0;
    std::uint64_t m_streamingGeneration = 0;

    std::uint64_t m_streamingSequence = 0;
    // S0.8B: the Renderer holding this catalog's queued geometry copies (it outlives every scene catalog).
    Renderer* m_geometryRenderer = nullptr;
    bool m_streamingExpensiveAdvanced = false;

    bool m_textureStreamingEnabled = false;
    bool m_streamingReported = false;

    // Memory expansion phase E: texture mip streaming (FileSceneMipStreaming.cpp). Each texture published by streaming keeps
    // the mip range its materials' GPU feedback asks for: finer levels load from the preparation service (DDS cache, pak entry)
    // through the copy queue, coarser ones copy GPU to GPU; the texture is recreated at the new size in Engine's pool and the
    // material table republished binding-only (a new SRV in the same rows). The LiveTexture keeps its address.
    struct MipStreamingTexture
    {
        TextureCacheKey key;
        unsigned int fullWidth = 0;
        unsigned int fullHeight = 0;
        unsigned int fullMips = 0;
        DXGI_FORMAT resourceFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
        // The coarsest level that may become the top (levels from the 256-texel floor down stay resident).
        unsigned int maximumTop = 0;
        // The full chain's level the live resource starts at.
        unsigned int residentTop = 0;
        std::uint64_t fullBytes = 0;
        std::uint64_t residentBytes = 0;
        // Hysteresis: since when the feedback has wanted a coarser top, and the finest top it wanted since.
        std::chrono::steady_clock::time_point coarserSince{};
        unsigned int coarserFinest = 0;
        std::chrono::steady_clock::time_point lastSeen{};
        // Pressure mip bias (levels added to the wanted top).
        unsigned int bias = 0;
        enum class Job { None, Copying, Preparing, Uploading, Ready };
        Job job = Job::None;
        unsigned int jobTop = 0;
        std::uint64_t cpuTicket = 0;
        std::uint64_t gpuTicket = 0;
        // Preparing: the full chain once the preparation service delivered it, until the renderer accepts the upload.
        std::shared_ptr<const PreparedProjectTexture> prepared;
        std::chrono::steady_clock::time_point retryAfter{};
        // Ready: the recreated texture, published by the next PublishMipSwaps.
        Texture ready;

        MipStreamingTexture() = default;
        MipStreamingTexture(const MipStreamingTexture&) = delete;
        MipStreamingTexture& operator=(const MipStreamingTexture&) = delete;
        ~MipStreamingTexture()
        {
            ready.Shutdown();
        }
    };
    std::map<LiveTexture*, MipStreamingTexture> m_mipStreaming;
    struct MipStreamingCounters
    {
        std::uint64_t grows = 0;
        std::uint64_t shrinks = 0;
        std::size_t swapsLastFrame = 0;
        std::uint64_t lastFeedbackSerial = 0;
        std::uint64_t reportedSwaps = 0;
        std::chrono::steady_clock::time_point lastReport{};
        std::chrono::steady_clock::time_point pressureChanged{};
        std::chrono::steady_clock::time_point biasStep{};
        int pressure = 0;
    };
    MipStreamingCounters m_mipCounters;
    // The last readbacks (the G-buffer records an eighth of the screen per frame) and their per-row minimum.
    std::vector<std::vector<std::uint32_t>> m_mipFeedbackHistory;
    std::size_t m_mipFeedbackNext = 0;
    std::vector<std::uint32_t> m_mipFeedbackCombined;
    void RegisterMipStreamingTexture(const TextureCacheKey& key, LiveTexture& live);
    void AdvanceMipStreaming();
    void CancelMipStreamingJob(MipStreamingTexture& state);
    void CancelMipStreaming();
    bool PublishMipSwaps();
    void ReportMipStreaming(bool force);

    void QueueMaterialTextures(const MaterialCacheKey& key, const MaterialAssetData& data);
    bool IsCurrentStreamingBinding(const StreamingBinding& binding, const TextureCacheKey& texture,
        const Scene& scene) const;
    void ResetStreamingTexture(StreamingTexture& texture);
    void FailStreamingTexture(StreamingTexture& texture, const std::string& error);
    TextureSource ValidateStreamingSource(const TextureCacheKey& key, const StreamingTexture& texture) const;
    void AdvanceStreamingTexture(const TextureCacheKey& key, StreamingTexture& texture, const Scene& scene,
        const std::function<bool(const AssetID&, const MaterialAssetData&)>& mayPublish);
    bool PublishStreamingTexture(const TextureCacheKey& key, StreamingTexture& texture, const Scene& scene,
        const std::function<bool(const AssetID&, const MaterialAssetData&)>& mayPublish);
    void ReportTextureStreaming();

    std::map<TextureCacheKey, Texture> m_projectTextures;

    std::map<TextureCacheKey, TextureSource> m_projectTextureSources;

    // Borrowed for the initialized catalog lifetime; Engine owns these GPU services.
    ID3D12Device* m_device = nullptr;

    ResourceUploader* m_uploader = nullptr;

    DescriptorHeap* m_descriptorHeap = nullptr;

    Mesh m_sphereMesh;
    ImportedMesh m_sphereGeometry;

    // builtin:triangle: one 4x4 right triangle in the XZ plane facing +Y.
    Mesh m_triangleMesh;
    ImportedMesh m_triangleGeometry;

    // builtin:plane: a 2 x 2 quad in the XZ plane facing +Y (the built-in scenes' floor and mirrors).
    Mesh m_planeMesh;
    ImportedMesh m_planeGeometry;
    const Mesh* FindBuiltinMesh(std::string_view reference) const noexcept;

    // RegisterGeneratedMesh's meshes by reference (stable addresses: residency and slots borrow them).
    struct GeneratedMesh
    {
        Mesh mesh;
        ImportedMesh geometry;
    };
    std::map<std::string, std::unique_ptr<GeneratedMesh>, std::less<>> m_generatedMeshes;

    Texture m_whiteTexture;

    Material m_defaultMaterial;

    // Memory expansion phase C: level references and the warm cache (FileSceneWarmCache.cpp).
    struct LevelReferences
    {
        std::map<std::string, std::uint32_t> meshes;
        std::map<std::string, std::uint32_t> materials;
    };
    std::map<std::size_t, LevelReferences> m_levelReferences;
    // The levels' counts summed, by reference.
    std::map<std::string, std::uint32_t, std::less<>> m_meshReferences;
    std::map<std::string, std::uint32_t, std::less<>> m_materialReferences;
    struct WarmEntry
    {
        bool mesh = true;
        // The asset ID (AssetID::ToString).
        std::string id;
        std::uint64_t bytes = 0;
        // The renderer's last submitted frame when the entry was found unbound: no later frame uses it, so eviction waits
        // for this fence.
        std::uint64_t fence = 0;
    };
    // Oldest first (by the order they entered).
    std::map<std::uint64_t, WarmEntry> m_warmCache;
    std::uint64_t m_warmSequence = 0;
    // Asset IDs whose last level reference went; the next sweep moves the unbound ones into the warm cache.
    std::set<std::string, std::less<>> m_releasedMeshes;
    std::set<std::string, std::less<>> m_releasedMaterials;
    // Evicted asset IDs (a level referencing one again is a miss: IO and upload).
    std::set<std::string, std::less<>> m_evictedMeshes;
    std::set<std::string, std::less<>> m_evictedMaterials;
    WarmCacheStatistics m_warmStatistics;
    std::uint64_t m_warmSweeps = 0;
    // Frames AdvanceWarmCache ran; while entries over the limit stay blocked, a sweep is retried only every few frames.
    std::uint64_t m_warmFrame = 0;
    std::uint64_t m_warmRetryFrame = 0;
    void ChangeReferences(const LevelReferences& references, bool add);
    void SweepReleasedAssets(const Scene& scene, std::uint64_t submissionFence);
    std::uint64_t MaterialTextureBytes(const Material& material) const;
    bool EvictWarmMesh(Renderer& renderer, const std::string& id);
    bool EvictWarmMaterial(Renderer& renderer, const std::string& id);
    void RequeueEvictedMaterial(const std::string& id);
    std::uint64_t WarmCacheLimitBytes() const;
    void ShutdownWarmCache();
    void PublishWarmCacheActivity() const;

    bool m_initialized = false;

    VertexLayout m_vertexLayout;

    Pipeline m_pipeline;
};
