#pragma once

#include "Renderer/GBuffer.h"
#include "Renderer/Mesh.h"
#include "Renderer/RenderTarget.h"
#include "Renderer/Vertex.h"
#include "Renderer/Passes/ToneMapPass.h"
#include "MaterialPreviewRequest.h"
#include "Renderer/ProjectTextureLoader.h"
#include "assets/AssetRecord.h"
#include "MaterialThumbnailDiskCache.h"
#include "MaterialThumbnailValidation.h"
#include "MaterialThumbnailWorker.h"
#include "MeshThumbnailPreparation.h"
#include "assets/ProjectAssetRegistry.h"

#include <optional>
#include <map>
#include <tuple>
#include <vector>
#include <deque>
#include <chrono>
#include <span>
#include <future>
#include <list>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <wrl/client.h>

class DescriptorHeap;
class ResourceUploader;
class ShaderLibrary;
class ProjectAssetRegistry;
class ProjectPaths;

// Renderer-owned resources, independent of the active scene and its material tables.
class MaterialPreviewRenderer
{
#if defined(ENGINE_HAS_VERIFICATION)
    friend class ThumbnailSchedulingVerification;
    friend class EditorSpeedVerification;
#endif

    public:
    static constexpr unsigned int kExtent = 256;
    // Material generation budget: Asset Browser tiles admitted to request a thumbnail at once, and the
    // Scene Object Inspector's own request limit.
    static constexpr size_t kThumbnailCapacity = 16;

    // Material residency budget: completed Asset Browser material images kept displayed and pinned
    // without admission, so rotation does not hide or regenerate finished thumbnails. Material fixes (2026-12-24): finished
    // images are SRV-only display textures (no RTV), allocated on demand, so a folder of a few hundred materials keeps every
    // visible thumbnail; rotation only starts above this many visible materials.
    static constexpr size_t kThumbnailResidentCapacity = 512;

    // Generation budget: Asset Browser tiles admitted to request and prepare a thumbnail at once.
    static constexpr size_t kMeshThumbnailCapacity = 8;

    // Residency budget: completed Asset Browser images kept alive (one 256x256 RGBA8 display texture and
    // one SRV each; renders go through the shared thumbnail target). Separate from generation so a visible set larger than
    // the generation budget keeps its finished thumbnails instead of regenerating them on every admission rotation.
    static constexpr size_t kMeshResidentImageCapacity = 256;
    enum class MeshThumbnailConsumer : unsigned int { AssetBrowser = 1, SceneInspector = 2 };

    // Recording borrows this context for the duration of a call.
    // They must not begin, close, submit, wait for, or abort command recording.
    struct RecordingContext
    {
        ID3D12GraphicsCommandList* commandList = nullptr;
        unsigned int frameSlot = 0;
        unsigned int brdfLUTIndex = 0;
        unsigned int averageAlbedoLUTIndex = 0;
        std::uint64_t generation = 0;
    };

    MaterialPreviewRenderer() = default;
    MaterialPreviewRenderer(const MaterialPreviewRenderer&) = delete;
    MaterialPreviewRenderer& operator=(const MaterialPreviewRenderer&) = delete;

    bool Initialize(
        ID3D12Device* device,
        ShaderLibrary& shaders,
        ResourceUploader& uploader,
        DescriptorHeap& rtvHeap,
        DescriptorHeap& dsvHeap,
        DescriptorHeap& resourceHeap);

    // Caller supplies an acquired frame slot and binds the shared resource heap.
    bool Record(const RecordingContext& context);
    void SetRequest(const std::optional<MaterialPreviewRequest>& request);
    // Called before Renderer recording. Only changed dependencies can upload.
    void PrepareTextures(const std::optional<MaterialPreviewRequest>& request, const ProjectAssetRegistry& registry);
    bool BeginRecording(std::uint64_t generation);
    bool ConfirmSubmission(std::uint64_t generation, std::uint64_t submissionFence);
    bool DiscardRecording(std::uint64_t generation);
    void MarkSubmissionUncertain(std::uint64_t generation);
    bool IsQuarantined() const noexcept
    {
        return m_quarantined;
    }
    std::optional<MaterialPreviewImage> GetImage(const DescriptorHeap& heap) const;

    // Asset editor tabs AE8: what the mesh tab's Details and viewport overlays show of the mesh an interactive view
    // previews (its levels, bounds, and sampled normals and UVs of the selected level, in the preview's normalized space).
    struct InteractiveMeshInfo
    {
        std::string reference;
        bool loading = false;
        std::string error;

        struct Level
        {
            size_t vertices = 0;
            size_t triangles = 0;
            // The largest distance (mesh units) between this level's surface and level 0's.
            float error = 0.0f;
        };
        std::vector<Level> levels;
        // Mesh units (metres after the import units).
        Vector3 boundsMin;
        Vector3 boundsMax;
        bool wind = false;
        size_t materialSlots = 0;
        // The material slots (id, name) in slot order.
        std::vector<std::pair<std::string, std::string>> slots;

        // Normalized preview space (the model transform the renderer draws with).
        Matrix4 model = Matrix4::Identity();
        // The level the samples below belong to; normals as line pairs (start, end), UVs as triangles (u, v) x 3.
        unsigned int sampledLevel = UINT_MAX;
        std::vector<Vector3> normalLines;
        std::vector<float> uvTriangles;
    };
    // Null while no interactive view previews a mesh. Samples are rebuilt (bounded) when the level changes.
    const InteractiveMeshInfo* GetInteractiveMeshInfo(unsigned int level);

    // The stats overlay: the textures the interactive view's material uses (count, GPU bytes) and its target size.
    struct InteractiveStatistics
    {
        unsigned int textures = 0;
        std::uint64_t textureBytes = 0;
        unsigned int attachmentWidth = 0;
        unsigned int attachmentHeight = 0;
    };
    InteractiveStatistics GetInteractiveStatistics() const;

    // Bounded asynchronous request acceptance. Preparation runs at the pre-recording poll.
    bool RequestSavedThumbnail(
        const ProjectPaths& paths,
        const ProjectAssetRegistry& registry,
        const AssetID& id,
        std::uint64_t completedFence,
        std::string& error);

    // Main-thread mesh requests/polling, outside command recording.
    bool RequestMeshThumbnail(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
        const AssetID& id, std::uint64_t& ticket, std::string& error,
        MeshThumbnailConsumer consumer = MeshThumbnailConsumer::AssetBrowser);
    void PollMeshThumbnailPreparation(const ProjectPaths& paths, const ProjectAssetRegistry& registry);
    void PollMeshThumbnailGPUCompletion(std::uint64_t completedFence)
    {
        PollMeshGPUFences(completedFence);
    }
    // Main-thread borrow valid until the next poll, discard, or shutdown.
    // Prepared geometry becomes empty after transfer to the preview-owned GPU job.
    const MeshThumbnailPreparation::Job* GetMeshThumbnailPreparation(std::uint64_t ticket) const noexcept;
    void CancelMeshThumbnailPreparation(std::uint64_t ticket);
    void DiscardMeshThumbnailPreparation(std::uint64_t ticket,
        MeshThumbnailConsumer consumer = MeshThumbnailConsumer::AssetBrowser);
    struct MeshThumbnailImage
    {
        D3D12_GPU_DESCRIPTOR_HANDLE srv{};
        MeshThumbnailPreparation::Identity identity;
    };
    std::optional<MeshThumbnailImage> GetMeshThumbnailImage(const DescriptorHeap& heap, std::uint64_t ticket);

    // Descriptor-pressure reclaim hook. Releases the image SRV/RTV of mesh thumbnail jobs that
    // are idle under the same rule as capacity eviction: not recorded, not awaiting display
    // submission, both fences retired and no geometry in flight. Requesters re-request later.
    // Main thread, outside preview recording. Returns the number of jobs released.
    size_t ReleaseIdleMeshThumbnailImages();
    std::string GetMeshThumbnailError(std::uint64_t ticket) const;
    // Calling this marks a current-frame display use; the descriptor remains Renderer-owned.
    std::optional<MaterialPreviewImage> GetThumbnailImage(const DescriptorHeap& heap);
    std::optional<MaterialPreviewImage> GetThumbnailImage(
        const DescriptorHeap& heap, const ProjectPaths& paths, const AssetID& id);
    // Resident fast path for a saved-thumbnail image the caller already displayed (its cacheSlot and
    // cacheSerial). O(1): no request, registry, path or working-set processing. Display pins the image for
    // this working set exactly like GetThumbnailImage; ValidationDue means the image is still current but its
    // periodic validation is due, so the caller takes the full request path this frame; Invalid means the
    // entry was reassigned, invalidated or is unusable, and the handle must be dropped.
    enum class ResidentThumbnail { Display, ValidationDue, Invalid };
    ResidentThumbnail PinResidentThumbnail(const DescriptorHeap& heap, size_t slot, std::uint64_t serial,
        D3D12_GPU_DESCRIPTOR_HANDLE& srv);

    // Stops queued work only. Recorded/submitted jobs and images retain lifetime protection.
    void DiscardThumbnailRequests();
    // UI begins one enumeration; bounded Browser and Inspector requests share the pinned working set.
    void BeginThumbnailWorkingSet();
    // Explicit Refresh can invalidate immediately, without waiting for throttled revalidation.
    void InvalidateThumbnailImages();
    void InvalidateThumbnailSource(const std::filesystem::path& path);
    // Editor speed P4: displayed images keep showing and are revalidated at their next request (a project file changed or the
    // registry revision moved); unchanged materials keep their images. The interval is how long a validated image is trusted
    // without such a trigger (1 s by default; the Engine lengthens it while its project file watcher runs).
    void RevalidateThumbnailImages();
    void SetThumbnailValidationInterval(std::chrono::milliseconds interval);
    void PollThumbnailCapture(std::uint64_t completedFence);

    // Caller must prove GPU completion before teardown once preview recording exists.
    // Descriptor heaps must remain alive until this returns. No destructor cleanup.
    void Shutdown();

    private:
    // Material preview textures: project root, AssetID, interpretation, path, timestamp, size and a version tag.
    using TextureKey = std::tuple<std::filesystem::path, std::string, ProjectTextureInterpretation,
        std::filesystem::path, std::filesystem::file_time_type, std::uintmax_t, std::string>;

    // Browser residents (admitted and resident tiles together never exceed kThumbnailResidentCapacity)
    // plus the Inspector's kThumbnailCapacity visible slots. One 256x256 RGBA8 display texture and SRV each (no RTV:
    // renders go to m_thumbnailTarget and are copied in), created on first assignment and released after kIdleImageRelease
    // without display (sooner above kIdleImageSoftLimit allocated).
    static constexpr size_t kThumbnailImageCapacity = kThumbnailResidentCapacity + kThumbnailCapacity;
    MeshThumbnailPreparation m_meshPreparation;
    // Recording-only borrows. Caller retains buffers/ranges through submission
    // and GPU completion; describing geometry never allocates GPU resources.
    struct PreviewGeometry
    {
        D3D12_VERTEX_BUFFER_VIEW vertices{};
        D3D12_INDEX_BUFFER_VIEW indices{};
        std::span<const MeshSubmesh> ranges;

        MeshBounds bounds;
        Matrix4 model = Matrix4::Identity();

        unsigned int indexCount = 0;
    };

    struct PreviewFraming
    {
        Matrix4 viewProjection = Matrix4::Identity();
        Vector3 eye;
    };

    // One active geometry allocation (64 MiB), one staging slice (8 MiB), and the resident browser
    // images plus one Scene Object Inspector image. Least recently displayed images are evicted first.
    static constexpr size_t kMeshImageCapacity = kMeshResidentImageCapacity + 1;
    static_assert(kMeshImageCapacity + kMeshThumbnailCapacity + 1 <= MeshThumbnailPreparation::kJobCapacity,
        "Resident images and in-flight generation must both fit the preparation entries.");
    static constexpr size_t kMeshUploadBytes = 8 * 1024 * 1024;
    struct MeshGPUJob
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> vertices;
        Microsoft::WRL::ComPtr<ID3D12Resource> indices;
        Microsoft::WRL::ComPtr<ID3D12Resource> staging;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        ImportedMesh geometry;
        std::vector<PackedVertex> packedVertices;
        MaterialThumbnailDiskCache::Image cachedPixels;
        MaterialThumbnailDiskCache::Source diskSource;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        std::uint64_t imageBytes = 0;
        // Material fixes: the finished image (SRV only). Renders draw into m_thumbnailTarget and are copied here.
        Texture color;
        PreviewFraming framing;
        Matrix4 model = Matrix4::Identity();
        MeshThumbnailPreparation::Identity identity;
        std::string error;

        size_t copiedBytes = 0;
        size_t recordedBytes = 0;
        std::uint64_t ticket = 0;
        std::uint64_t fence = 0;
        std::uint64_t displayFence = 0;

        // Value of m_meshDisplayClock at the last display lookup; orders capacity eviction.
        std::uint64_t lastDisplayUse = 0;
        bool displayed = false;
        bool recorded = false;
        bool rendered = false;
        bool renderRecorded = false;
        bool ready = false;
        bool stale = false;
        bool validating = false;
        bool awaitingDisplaySubmission = false;
        bool diskHit = false;
        bool persistenceAttempted = false;
    };
    std::deque<MeshGPUJob> m_meshJobs;
    std::uint64_t m_meshDisplayClock = 0;
    std::vector<std::uint64_t> m_meshTickets;
    std::map<std::uint64_t, unsigned int> m_meshConsumers;
    std::uint64_t m_meshCompletedFence = 0;
    bool m_meshTurn = false;
    std::future<void> m_meshWriter;

    bool RecordMeshJob(const RecordingContext& context);
    bool HasMeshWork() const;
    void PollMeshGPUFences(std::uint64_t completedFence);
    void PrepareMeshGPUJob(std::uint64_t ticket);
    bool RecordCachedMeshImage(const RecordingContext& context, MeshGPUJob& job);
    void RecordMeshReadback(const RecordingContext& context, MeshGPUJob& job);
    void PersistMeshImage(MeshGPUJob& job);

    static bool DescribeGeometry(const Mesh& mesh, const Matrix4& model,
        PreviewGeometry& geometry, std::string& error);
    static bool FrameMeshBounds(const MeshBounds& bounds, PreviewFraming& framing,
        Matrix4& model, std::string& error);
    // Asset editor tabs: an interactive view's attachments, size, lighting flags (the shader's PreviewFlag*), draw
    // mode and ground. The defaults are the fixed 256x256 studio render of the Inspector and thumbnails.
    struct PassOptions
    {
        GBuffer* gBuffer = nullptr;
        RenderTarget* hdrColor = nullptr;
        unsigned int width = kExtent;
        unsigned int height = kExtent;
        unsigned int flags = 0;
        bool surface = true;
        bool wireframe = false;
        const PreviewGeometry* ground = nullptr;
        // P5-1: the material slot drawn with the material; other submeshes neutral grey (-1: all take the material).
        int selectedSlot = -1;
    };
    bool RecordGeometryJob(const RecordingContext& context, GPUMaterial material,
        const std::array<Texture*, 10>& textures, RenderTarget& displayColor,
        const PreviewGeometry& geometry, const PreviewFraming& framing, const PassOptions& options = {});

    bool InitializePipelines(ID3D12Device* device, ShaderLibrary& shaders);

    // Asset editor tabs AE2/AE8 (MaterialPreviewInteractive.cpp): an interactive view renders at its own size into
    // its own attachments, allocated on first use and released (after the GPU is done with them) once no view has used
    // them for a few seconds, so nothing is held while no asset tab shows a preview.
    struct Attachments
    {
        GBuffer gBuffer;
        RenderTarget hdrColor;
        RenderTarget displayColor;
        unsigned int width = 0;
        unsigned int height = 0;
        // The last submission that used them (a retired set waits for it to complete).
        std::uint64_t fence = 0;
    };
    struct InteractiveMesh
    {
        std::filesystem::path project;
        std::string reference;
        // The import settings it was loaded with (a change in the registry reloads it).
        MeshImportUnits units;
        std::future<std::shared_ptr<ImportedMesh>> loading;
        std::shared_ptr<ImportedMesh> geometry;
        // Level 0 and the coarser levels, uploaded once the geometry arrives.
        std::vector<std::unique_ptr<Mesh>> levels;
        InteractiveMeshInfo info;
        std::uint64_t fence = 0;
    };
    struct RetiredResources
    {
        std::unique_ptr<Attachments> attachments;
        std::unique_ptr<InteractiveMesh> mesh;
        std::uint64_t fence = 0;
    };
    std::unique_ptr<Attachments> m_interactive;
    std::unique_ptr<InteractiveMesh> m_interactiveMesh;
    std::vector<RetiredResources> m_retired;
    std::chrono::steady_clock::time_point m_interactiveLastUse{};
    bool m_interactiveRecorded = false;
    Mesh m_cube;
    Mesh m_plane;
    Mesh m_cylinder;
    Mesh m_ground;
    Pipeline m_wireframePipeline;

    bool InitializeInteractiveShapes(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& resourceHeap);
    bool InitializeInteractivePipelines(ID3D12Device* device, ShaderLibrary& shaders, const PipelineDescription& geometry);
    // Main thread, outside recording: (re)allocates attachments, loads and uploads the view's mesh, retires unused ones.
    void PrepareInteractive(const std::optional<MaterialPreviewRequest>& request, const ProjectAssetRegistry& registry);
    void RetireInteractive(std::uint64_t completedFence);
    bool RecordInteractiveJob(const RecordingContext& context, const MaterialPreviewRequest& request,
        const std::array<Texture*, 10>& textures);
    void ShutdownInteractive();

    struct TextureDependencies
    {
        std::array<Texture*, 10> textures{};
        std::optional<MaterialPreviewRequest> request;
        bool ready = false;
        // Material fixes: every referenced texture is bound (none is still decoding or uploading). Until then the preview
        // renders with the textures it has (scalar fallbacks for the rest) and renders again as each one arrives.
        bool complete = false;
    };

    struct InspectorState
    {
        // The owned request includes the Inspector's independent yaw/pitch and revision.
        std::optional<MaterialPreviewRequest> request;
        bool outputValid = false;
        bool recorded = false;

        TextureDependencies dependencies;
        RenderTarget displayColor;
    };

    struct ThumbnailImage
    {
        // Material fixes: SRV-only display texture (no RTV); empty until assigned and after an idle release.
        Texture color;
        std::filesystem::path projectRoot;
        std::string materialIdentity;
        std::string fingerprint;
        std::uint64_t revision = 0;
        std::uint64_t generationFence = 0;
        std::uint64_t displayFence = 0;
        std::uint64_t lastUse = 0;
        bool ready = false;
        bool stale = false;
        bool recorded = false;
        bool awaitingDisplaySubmission = false;
        // A thumbnail job writes this image (until its submission completed): never reassigned meanwhile.
        bool busy = false;
        std::chrono::steady_clock::time_point nextValidation{};

        // Fixed position in m_thumbnailImages, and the assignment serial that resident handles must match.
        size_t slot = SIZE_MAX;
        std::uint64_t serial = 0;

        // Working-set epoch in which a resident fast-path lookup pinned this image.
        std::uint64_t pinnedEpoch = 0;
        // Material fixes: last display or request (idle release of the texture).
        std::chrono::steady_clock::time_point lastSeen{};
    };

    // Editor speed P2/P6: a request holds the shared registry snapshot of its revision, never a copy of the registry.
    struct ThumbnailRequest
    {
        std::filesystem::path projectRoot;
        std::shared_ptr<const ProjectAssetRegistry> registry;
        AssetID id;
        // An image of this material is displayed and only due for validation: the low-priority lane.
        bool revalidation = false;
    };

    // Editor speed P2/P3: one prepared thumbnail on its way to a display image. The worker prepared it; the main thread
    // uploads its pixels (disk hit) or textures, records the copy or the render into the destination image, and reads the
    // render back for the disk cache. Several jobs are in flight at once; each writes its own destination image, so no
    // scratch target is shared between them except the G-buffer and HDR target, used one render at a time on the list.
    struct ThumbnailJob
    {
        MaterialThumbnailWorker::Result prepared;
        ThumbnailImage* destination = nullptr;
        std::uint64_t revision = 0;

        // Render jobs: the cache keys of their textures and, once uploaded, the cached textures.
        std::array<std::optional<TextureKey>, 10> textureKeys;
        std::array<Texture*, 10> textures{};

        size_t uploadSlice = SIZE_MAX;
        size_t readbackSlice = SIZE_MAX;

        // Recorded into the current (unconfirmed) recording; submitted with `fence`.
        bool recorded = false;
        bool submitted = false;
        bool capture = false;
        bool failed = false;
        std::uint64_t fence = 0;
    };

    // Shared scratch attachments are reused serially on the caller's command list.
    // This operation never changes consumer requests/readiness or owns its borrowed inputs.
    bool RecordJob(
        const RecordingContext& context,
        GPUMaterial material,
        float yaw,
        float pitch,
        const std::array<Texture*, 10>& textures,
        RenderTarget& displayColor);

    enum class TexturePreparation { Unchanged, Ready, Deferred, Failed };
    TexturePreparation PrepareJobTextures(
        const std::optional<MaterialPreviewRequest>& request,
        const ProjectAssetRegistry& registry,
        TextureDependencies& dependencies);
    bool ReclaimTexture(const std::array<Texture*, 10>& preparing);

    // Material fixes (2026-12-24): the Inspector's and asset tabs' preview textures are decoded on the thumbnail worker (from
    // the level of at least kPreviewTextureExtent texels down) and uploaded under the frame's thumbnail budget; the main
    // thread never decodes. Keys resolve again only when the request or registry changes, or every kPreviewKeyRecheck.
    static constexpr unsigned int kPreviewTextureExtent = 1024;
    static constexpr std::chrono::milliseconds kPreviewKeyRecheck{1000};
    struct PreviewTextureLoad
    {
        std::uint64_t ticket = 0;
        std::unique_ptr<PreparedTextureUpload> upload;
        bool failed = false;
    };
    std::map<TextureKey, PreviewTextureLoad> m_previewLoads;
    std::uint64_t m_previewTicket = 0;
    std::array<std::optional<TextureKey>, 10> m_previewKeys;
    struct PreviewKeySignature
    {
        std::filesystem::path projectRoot;
        std::array<std::optional<std::string>, 10> textures;
        unsigned int dependencyRevision = 0;
        std::uint64_t registryRevision = 0;
        bool operator==(const PreviewKeySignature&) const = default;
    };
    std::optional<PreviewKeySignature> m_previewSignature;
    std::chrono::steady_clock::time_point m_previewKeysResolved{};
    // A preview texture became available or failed since the last PrepareJobTextures.
    bool m_previewLoadsChanged = false;
    void ResolvePreviewKeys(const MaterialPreviewRequest& request, const ProjectAssetRegistry& registry);
    void PollPreviewTextureLoads(std::uint64_t completedFence);
    bool RecordPreviewTextureUploads(const RecordingContext& context);

    // Editor speed P2/P3: the main-thread half of saved material thumbnails.
    void ProcessThumbnailRequests(std::uint64_t completedFence);
    void ApplyThumbnailResults(std::uint64_t completedFence);
    bool StartThumbnailJob(MaterialThumbnailWorker::Result& result, std::uint64_t completedFence);
    void PollThumbnailJobs(std::uint64_t completedFence);
    bool ResolveThumbnailJobTextures(ThumbnailJob& job);
    bool RecordThumbnailUploads(const RecordingContext& context);
    bool RecordThumbnailJob(const RecordingContext& context, ThumbnailJob& job);
    void FailThumbnailJob(ThumbnailJob& job, const std::string& error);
    void MarkThumbnailStale(const std::filesystem::path& root, const std::string& identity);
    bool IsThumbnailInFlight(const std::filesystem::path& root, const AssetID& id) const;
    const std::shared_ptr<const ProjectAssetRegistry>& ThumbnailRegistrySnapshot(const ProjectAssetRegistry& registry);
    ThumbnailImage* AcquireThumbnailImage(std::uint64_t completedFence,
        const std::filesystem::path& root, const std::string& identity);
    bool IsThumbnailAdmitted(const std::filesystem::path& root, const std::string& identity) const;
    bool CanAcquireThumbnailImage(std::uint64_t completedFence,
        const std::filesystem::path& root, const std::string& identity) const;
    ThumbnailImage* FindThumbnailImage(const std::filesystem::path& root, const std::string& identity);

    // Material fixes: the one render target saved material and mesh thumbnail renders draw into, serially on the frame list;
    // each render is copied into its display texture (and read back from here for the disk cache).
    RenderTarget m_thumbnailTarget;
    // Copies m_thumbnailTarget (after a render) into `destination` (left in PIXEL_SHADER_RESOURCE).
    void CopyThumbnailTarget(ID3D12GraphicsCommandList* commandList, Texture& destination);
    // Creates an empty SRV-only 256x256 RGBA8 display texture.
    bool CreateThumbnailDisplay(Texture& texture, const wchar_t* name);
    // An image texture nobody displayed or requested for kIdleImageRelease is released; with more than kIdleImageSoftLimit
    // textures allocated, already after kIdleImageReleaseUnderPressure.
    static constexpr std::chrono::seconds kIdleImageRelease{300};
    static constexpr std::chrono::seconds kIdleImageReleaseUnderPressure{60};
    static constexpr size_t kIdleImageSoftLimit = 256;
    void ReleaseIdleThumbnailImages(std::uint64_t completedFence);
    std::chrono::steady_clock::time_point m_lastIdleImageRelease{};

    Pipeline m_geometryPipeline;
    // Two-sided materials: the same G-buffer pass without back-face culling.
    Pipeline m_twoSidedGeometryPipeline;
    Pipeline m_lightingPipeline;
    // Forward transparency F0: emissive materials' emission added after lighting (same geometry, depth EQUAL).
    Pipeline m_emissionPipeline;
    ToneMapPass m_toneMap;

    Mesh m_sphere;
    GBuffer m_gBuffer;

    RenderTarget m_hdrColor;

    InspectorState m_inspector;
    // Every pinned image may have one queued validation or generation.
    static constexpr size_t kThumbnailQueueCapacity = kThumbnailImageCapacity;
    // Stable nodes: jobs borrow cache entries until their capture completes.
    std::deque<ThumbnailImage> m_thumbnailImages;
    // Generation requests first; displayed images due for validation wait in their own lane.
    std::deque<ThumbnailRequest> m_thumbnailRequests;
    std::deque<ThumbnailRequest> m_thumbnailRevalidations;

    // Editor speed P2/P3: worker, prepared results waiting for a destination image, jobs in flight, and texture uploads.
    MaterialThumbnailWorker m_thumbnailWorker;
    static constexpr size_t kThumbnailWorkerRequests = 3;
    static constexpr size_t kThumbnailJobCapacity = 8;
    std::deque<MaterialThumbnailWorker::Result> m_thumbnailResults;
    std::list<ThumbnailJob> m_thumbnailJobs;
    // (root, material reference) of requests submitted to the worker and not yet answered.
    std::vector<std::pair<std::filesystem::path, std::string>> m_thumbnailDispatched;
    std::uint64_t m_thumbnailRevision = 0;
    std::chrono::milliseconds m_thumbnailValidationInterval{1000};
    std::shared_ptr<const ProjectAssetRegistry> m_thumbnailRegistry;
    std::map<TextureKey, std::unique_ptr<PreparedTextureUpload>> m_thumbnailUploads;
    DescriptorHeap* m_thumbnailRTVHeap = nullptr;
    DescriptorHeap* m_dsvHeap = nullptr;
    std::filesystem::path m_thumbnailProject;

    // Canonical form of m_thumbnailRootSource, resolved once per project root instead of per tile per frame.
    std::filesystem::path m_thumbnailRootSource;
    std::filesystem::path m_thumbnailRootCanonical;
    std::filesystem::path ResolveThumbnailRoot(const ProjectPaths& paths, std::error_code& error);
    std::string m_lastThumbnailIdentity;
    std::uint64_t m_thumbnailUseSerial = 0;

    // Never reset (including across recovery), so stale resident handles cannot match a new assignment.
    std::uint64_t m_thumbnailImageSerial = 0;
    std::uint64_t m_thumbnailWorkingSetEpoch = 0;
    bool IsThumbnailPinned(const ThumbnailImage& image) const;
    bool m_thumbnailWorkingSetActive = false;
    // Material fixes: material identities admitted this enumeration (all of the current project, m_thumbnailProject), hashed:
    // hundreds of tiles look themselves up every frame.
    std::unordered_set<std::string> m_thumbnailWorkingSet;
    // Material identity -> slots in m_thumbnailImages holding an assignment of it.
    std::unordered_map<std::string, std::vector<size_t>> m_thumbnailIndex;
    void IndexThumbnailImage(ThumbnailImage& image, const std::string& identity);

    // Persistent upload and readback allocations of kThumbnailSlices image slices each; a slice is reused only after the
    // submission that used it completed (and, for readback, after its pixels were copied out).
    static constexpr size_t kThumbnailSlices = 8;
    struct ThumbnailSlice
    {
        bool used = false;
        std::uint64_t fence = 0;
    };
    ID3D12Resource* m_thumbnailReadback = nullptr;
    ID3D12Resource* m_thumbnailUpload = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT m_thumbnailFootprint{};
    std::uint64_t m_thumbnailBufferSize = 0;
    std::uint64_t m_thumbnailSliceBytes = 0;
    std::array<ThumbnailSlice, kThumbnailSlices> m_uploadSlices{};
    std::array<ThumbnailSlice, kThumbnailSlices> m_readbackSlices{};
    size_t AcquireThumbnailSlice(std::array<ThumbnailSlice, kThumbnailSlices>& slices, std::uint64_t completedFence);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT ThumbnailSliceFootprint(size_t slice) const;

    bool m_initialized = false;

    ID3D12Device* m_device = nullptr;
    ResourceUploader* m_uploader = nullptr;
    DescriptorHeap* m_heap = nullptr;

    struct CachedTexture
    {
        Texture texture;
        std::uint64_t lastUse = 0;
        std::uint64_t submissionFence = 0;
        bool awaitingSubmission = false;
    };
    static constexpr size_t kTextureCapacity = 32;
    std::map<TextureKey, CachedTexture> m_textureCache;
    // Editor speed P2: saved-thumbnail textures (at most about 1k texels each) have their own cache beside the Inspector's.
    static constexpr size_t kThumbnailTextureCapacity = 40;
    std::map<TextureKey, CachedTexture> m_thumbnailTextures;
    bool ReclaimThumbnailTexture();
    // Marks a cached texture (either cache) as used by the recording in progress.
    void PinPreviewTexture(const Texture* texture);

    struct TargetState
    {
        RenderTarget* target;
        D3D12_RESOURCE_STATES state;
    };
    struct TextureState
    {
        CachedTexture* entry;
        std::vector<D3D12_RESOURCE_STATES> states;
        bool awaitingSubmission;
    };
    struct ImageState
    {
        ThumbnailImage* image;
        bool ready;
        bool recorded;
    };
    struct DisplayState
    {
        Texture* texture;
        std::vector<D3D12_RESOURCE_STATES> states;
    };
    struct RecordingSnapshot
    {
        std::vector<TargetState> targets;
        std::vector<TextureState> textures;
        std::vector<ImageState> images;
        // Material fixes: display textures (thumbnail images and mesh jobs).
        std::vector<DisplayState> displays;

        D3D12_RESOURCE_STATES depthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        std::uint64_t generation = 0;

        bool inspectorValid = false;

        // Asset editor tabs: the interactive attachments' depth state.
        D3D12_RESOURCE_STATES interactiveDepthState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    };
    std::optional<RecordingSnapshot> m_recording;
    bool m_quarantined = false;
    std::uint64_t m_completedTextureFence = 0;
    std::uint64_t m_textureUseSerial = 0;
};
