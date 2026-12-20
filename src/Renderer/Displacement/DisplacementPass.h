#pragma once

#include "Math/Matrix4.h"
#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/GeometryCulling.h"
#include "Renderer/MaterialTypes.h"
#include "Renderer/Pipeline.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

class DescriptorHeap;
class Mesh;
class ResourceUploader;
struct DeferredBufferUploadBatch;
class ShaderLibrary;
class Texture;
class UploadBuffer;
struct GPUMaterial;

// Close-range displacement (Close_Range_Displacement_Design.md §5-§6, build/disp/RC_Brief.md phase 2): the G-buffer draws of
// displaced materials (SurfaceDetailMode::GeometryWithParallaxFallback) near the camera. Every frame, inside the geometry
// pass after the occlusion-culled draws:
//   1. each draw's corner height table (CornerClear, CornerHeights);
//   2. the patch selection: one thread per base triangle, then one indirect dispatch per tree depth, frustum and Hi-Z
//      culled, ending in patch leaves (64 geomorphed triangles) and flat leaves (one triangle) (DisplacementSelect.hlsl);
//   3. per draw, one ExecuteIndirect of each mesh shader (DisplacementMesh.hlsl) with Triangle.hlsl's parallax pixel
//      shaders for the residual relief.
// Lists that overflow drop work (counted) and grow from the counts read back two frames later. A quality guard raises the
// smallest drawn edge (T_px) for all displaced meshes together when the pass's GPU time exceeds the budget, with
// hysteresis, and widens the geometry range (A_geo) if that is not enough.
class DisplacementPass
{
    public:
    static constexpr unsigned int VariantMasked = 1u;
    static constexpr unsigned int VariantTwoSided = 2u;
    static constexpr unsigned int VariantCount = 4u;
    // Triangle.hlsl's MaterialConstants (11) and TRIANGLE_DISPLACEMENT's displacementDraw.
    static constexpr unsigned int MaterialRootConstants = 11u;
    // LeafPrefix handles one group of draws.
    static constexpr std::uint32_t MaximumDraws = 256u;

    struct Settings
    {
        // T_px: the smallest edge drawn, in pixels at the internal resolution (the brief's range 3-12).
        float smallestEdgePixels = 4.0f;
        // A_geo: below this projected relief amplitude in pixels the surface flattens onto the base mesh.
        float geometryRangePixels = 2.0f;
        // The error rule (patch 15): a vertex is drawn as geometry only where the relief's change along its parent
        // segment projects to more than this share of T_px (0: the edge rule alone, every vertex of the edge rule drawn).
        float errorShare = 0.25f;
        // The quality guard: the GPU time budget for all displaced meshes (selection, evaluation, drawn geometry).
        float budgetMilliseconds = 0.5f;
        bool qualityGuard = true;
    };

    // A displaced material's Geometry settings (Inspector "Geometry" group).
    struct GeometrySettings
    {
        // Scales T_px down (2 = edges half as long); the drawn edge never goes below 3 pixels.
        float detail = 1.0f;
        // Scales how far geometry reaches (2 = displaced to twice the distance before POM takes over).
        float geometryRange = 1.0f;
        // Scales the ray tracing mesh's density (2 = half the finest edge).
        float rayDetail = 1.0f;
        // The morph ramp's length in octaves of distance (1: from 2 T_px to 4 T_px edges).
        float morphSmoothness = 1.0f;
        // Seams fade to the base surface (else both sides take the higher height); open edges fade (the default).
        bool seamFade = false;
        bool openEdgeFade = true;

        bool operator==(const GeometrySettings&) const = default;

        static GeometrySettings From(const MaterialDisplacementGeometry& material)
        {
            return {material.detail, material.geometryRange, material.rayDetail, material.morphSmoothness,
                material.seamFade, material.openEdgeFade};
        }
    };

    struct DrawRequest
    {
        Mesh* mesh = nullptr;
        Texture* heightTexture = nullptr;
        const GPUMaterial* material = nullptr;
        Matrix4 model;
        Matrix4 previousModel;
        std::uint32_t firstTriangle = 0;
        std::uint32_t triangleCount = 0;
        // MaterialConstants and the raster identity, as PrepareMaterialRange made them for the draw.
        std::uint32_t rootConstants[MaterialRootConstants] = {};
        // ObjectConstants with the mesh's vertex SRV (vertexBufferIndex).
        D3D12_GPU_VIRTUAL_ADDRESS objectConstants = 0;
        bool mirrored = false;
        unsigned int variant = 0;
        // Squared distance from the camera to the draw's bounds (for the draw limit; nearest first).
        float distanceSquared = 0.0f;
        // The caller's own index for the draw (Renderer: its parallax fallback).
        std::uint32_t userIndex = 0;
        GeometrySettings geometry;
    };

    struct FrameInput
    {
        Matrix4 viewProjection;
        Matrix4 unjitteredViewProjection;
        Matrix4 previousViewProjection;
        Matrix4 view;
        Matrix4 previousView;
        std::uint32_t renderHeight = 0;
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstants = 0;
        // The first culling pass's depth pyramid, or null (no Hi-Z culling).
        const GeometryCulling::PyramidView* pyramid = nullptr;
        unsigned int frameSlot = 0;
        std::uint64_t frameSerial = 0;
    };

    struct Statistics
    {
        bool valid = false;
        std::uint64_t frameSerial = 0;
        std::uint32_t draws = 0;
        std::uint32_t baseTriangles = 0;
        std::uint32_t patches = 0;
        std::uint32_t flats = 0;
        std::uint32_t culledTriangles = 0;
        std::uint32_t droppedNodes = 0;
        std::uint32_t droppedPatches = 0;
        std::uint32_t droppedFlats = 0;
        std::uint32_t deepestNode = 0;
        // Patches x 64 + flats (an upper bound: collapses remove some).
        std::uint64_t triangles = 0;
        double gpuMilliseconds = 0.0;
        // Of it: pyramids (first use only), corner heights, patch selection and leaf ordering.
        double selectionMilliseconds = 0.0;
        // The guard's current values.
        float smallestEdgePixels = 0.0f;
        float geometryRangePixels = 0.0f;
    };

    DisplacementPass();
    DisplacementPass(const DisplacementPass&) = delete;
    DisplacementPass& operator=(const DisplacementPass&) = delete;
    ~DisplacementPass();

    // H1 (load hitches): the pass's pipelines, created on a pipeline worker before the pass's first use (PreparePipelines) and
    // adopted by Initialize, so the first displaced draw no longer compiles them on the render thread.
    struct PreparedPipelines
    {
        static constexpr std::size_t ComputeCount = 12;
        std::array<ComputePipeline, ComputeCount> compute;
        std::array<Pipeline, VariantCount> patch;
        std::array<Pipeline, VariantCount> flat;
        const char* meshFile = nullptr;
        const char* pixelFile = nullptr;
        bool created = false;

        PreparedPipelines() = default;
        PreparedPipelines(const PreparedPipelines&) = delete;
        PreparedPipelines& operator=(const PreparedPipelines&) = delete;
        ~PreparedPipelines();
        void Shutdown();
    };

    // Free-threaded device methods and the given (private) shader library only; touches no pass or renderer state. False, with
    // nothing created, when mesh shaders are unavailable or a pipeline fails (Initialize then reports it as before).
    static bool PreparePipelines(ID3D12Device* device, ShaderLibrary& shaders, const PipelineDescription& opaque,
        const PipelineDescription& twoSided, PreparedPipelines& prepared);

    // opaque / twoSided: the G-buffer pipeline description (targets, depth, culling) without shaders or root parameters.
    // prepared: pipelines from PreparePipelines with the same descriptions, adopted (moved out) when complete; otherwise the
    // pipelines are created here.
    bool Initialize(ID3D12Device* device, ID3D12CommandQueue* queue, ShaderLibrary& shaders, DescriptorHeap& heap,
        const PipelineDescription& opaque, const PipelineDescription& twoSided, PreparedPipelines* prepared = nullptr);
    void Shutdown();
    bool IsInitialized() const noexcept { return m_initialized; }

    Settings& GetSettings() noexcept { return m_settings; }
    // The project's displacement quality: T_px (3-12; ENGINE_DISPLACEMENT_EDGE_PIXELS wins) and the ray tracing mesh
    // budget. A smaller budget coarsens meshes built from then on.
    void SetProjectQuality(float smallestEdgePixels, std::uint64_t rayTracingBudgetBytes);
    const Statistics& GetLastStatistics() const noexcept { return m_statistics; }
    // T_px and A_geo after the quality guard.
    float GetSmallestEdgePixels() const noexcept { return m_settings.smallestEdgePixels * m_guardScale; }
    float GetGeometryRangePixels() const noexcept { return m_settings.geometryRangePixels * m_guardRangeScale; }

    // At the frame's start: the counters and timings this frame slot recorded two frames ago (its submission completed).
    void ReadStatistics(unsigned int frameSlot);

    // Inside the geometry pass, with the G-buffer targets bound. `draws` may be reordered and trimmed. Returns false when
    // nothing was drawn (the caller then draws the requests with parallax occlusion mapping).
    bool Record(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, ResourceUploader& uploader,
        UploadBuffer& upload, DescriptorHeap& heap, std::vector<DrawRequest>& draws, const FrameInput& input);

    // Editor view modes (Renderer::RecordViewMode): draws the patches the last Record drew this frame (frameSerial) again, with
    // the camera given (the output extent's, unjittered) and the view mode's pipelines, into the bound target and depth.
    // Mode: 0 hidden-line depth prepass, 1 Unlit, 2 Wireframe, 3 Shaded Wireframe. colorFormat / depthFormat: the view
    // mode's targets. Returns false (nothing recorded) when the patches were not drawn this frame or a pipeline is missing.
    bool RecordViewModeDraws(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, std::uint64_t frameSerial,
        unsigned int mode, D3D12_GPU_VIRTUAL_ADDRESS cameraConstants, DXGI_FORMAT colorFormat, DXGI_FORMAT depthFormat);

    // Ray tracing (design §5.10, build/disp/PROGRESS.md "Phase 3 plan"): per mesh, displaced materials and quantised
    // instance scale, a static mesh whose displaced submeshes are the patch trees selected with a camera-independent field
    // (finest edge `edge` in world units on that scale), built once (and again on edits) and traced instead of the base mesh. Its vertices carry the height g
    // their points represent, the residual relief march's reference at a hit.
    struct RaySubmesh
    {
        std::uint32_t firstTriangle = 0;
        std::uint32_t triangleCount = 0;
        // The material slot (the mesh's triangle slot value).
        std::uint32_t slot = 0;
        Texture* heightTexture = nullptr;
        float heightScale = 0.0f;
        float heightBias = 0.0f;
        float uvTransform[4] = {};
        bool twoSided = false;
        GeometrySettings geometry;
    };

    struct RayMeshRequest
    {
        Mesh* mesh = nullptr;
        // The instance's quantised scale (DisplacementMeshData::QuantisedInstanceScale); scaled false: as authored.
        float scale[3] = {1.0f, 1.0f, 1.0f};
        bool scaled = false;
        // The displaced submeshes (at most MaximumRaySubmeshes).
        std::vector<RaySubmesh> submeshes;
    };

    struct RayTracingSettings
    {
        // The finest edge, in world units on the instance's scale, and the most triangles a mesh may have; over it, the
        // edge coarsens.
        float finestEdge = 0.03f;
        // The error rule's threshold in metres of relief (design D5: 5 mm left to the residual march).
        float errorTolerance = 0.005f;
        std::uint32_t triangleCap = 256u * 1024u;
        // All displaced ray tracing meshes together (vertices, indices, slots, an estimate of the BLAS); over it, a
        // build coarsens.
        std::uint64_t budgetBytes = 256ull * 1024 * 1024;
    };

    struct RayTracingStatistics
    {
        std::uint32_t meshes = 0;
        std::uint32_t building = 0;
        std::uint64_t triangles = 0;
        std::uint64_t bytes = 0;
    };

    static constexpr std::uint32_t MaximumRaySubmeshes = 16u;

    // Memory expansion phase C (warm cache eviction): whether a ray tracing mesh or a height pyramid still names `mesh` or
    // `texture` (their entries age out once unused); the scene catalog frees neither while one does.
    bool ReferencesMesh(const Mesh* mesh) const;
    bool ReferencesTexture(const Texture* texture) const;

    // The finished mesh for a request, or nullptr while it is built (the request starts or continues the build).
    const Mesh* RequestRayTracingMesh(const RayMeshRequest& request, std::uint64_t frameSerial);
    // Once a frame, before the frame's BLAS builds: a step of the builds (at most one selection and one emission).
    void RecordRayTracingBuilds(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, ResourceUploader& uploader,
        UploadBuffer& upload, DescriptorHeap& heap, std::uint64_t frameSerial);
    RayTracingSettings& GetRayTracingSettings() noexcept { return m_raySettings; }
    const RayTracingStatistics& GetRayTracingStatistics() const noexcept { return m_rayStatistics; }

    private:
    struct Pyramid
    {
        const Texture* source = nullptr;
        ID3D12Resource* sourceResource = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        unsigned int srv = UINT32_MAX;
        std::vector<unsigned int> levelSRVs;
        std::vector<unsigned int> levelUAVs;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t levelCount = 0;
        // The height texture's own SRV and mip count (the vertices' true heights read it).
        unsigned int sourceSRV = UINT32_MAX;
        std::uint32_t sourceLevelCount = 0;
        std::uint64_t lastUsedSerial = 0;
    };

    struct Retired
    {
        Buffer buffer;
        Pyramid pyramid;
        std::uint64_t serial = 0;
    };

    const Pyramid* EnsurePyramid(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, UploadBuffer& upload,
        DescriptorHeap& heap, Texture& source, std::uint64_t serial);
    void ReleasePyramid(Pyramid& pyramid);
    void RetireBuffer(Buffer& buffer, std::uint64_t serial);
    void CollectRetired(std::uint64_t serial);
    void UpdateQualityGuard();

    bool m_initialized = false;
    DescriptorHeap* m_heap = nullptr;
    Settings m_settings;
    bool m_edgeOverride = false;
    Statistics m_statistics;

    ComputePipeline m_cornerClear;
    ComputePipeline m_cornerHeights;
    ComputePipeline m_selectInit;
    ComputePipeline m_selectSplit;
    ComputePipeline m_leafPrefix;
    ComputePipeline m_leafScatter;
    ComputePipeline m_pyramidFirst;
    ComputePipeline m_pyramidNext;
    std::array<Pipeline, VariantCount> m_patchPipelines;
    std::array<Pipeline, VariantCount> m_flatPipelines;
    // Editor view modes: [mode][variant], patch and flat mesh shaders; created on first use. The shader files Initialize chose.
    static constexpr unsigned int ViewModeCount = 4u;
    std::array<std::array<Pipeline, VariantCount>, ViewModeCount> m_viewModePatchPipelines;
    std::array<std::array<Pipeline, VariantCount>, ViewModeCount> m_viewModeFlatPipelines;
    std::array<bool, ViewModeCount> m_viewModePipelinesTried{};
    ShaderLibrary* m_shaders = nullptr;
    const char* m_meshFile = nullptr;
    const char* m_pixelFile = nullptr;
    // What the last Record drew: per draw its root constants (with the draw index), object constants, winding and variant,
    // and the mesh constants (an upload allocation of that frame).
    struct ViewModeDraw
    {
        std::uint32_t constants[MaterialRootConstants + 1] = {};
        D3D12_GPU_VIRTUAL_ADDRESS objectConstants = 0;
        bool mirrored = false;
        unsigned int variant = 0;
    };
    std::vector<ViewModeDraw> m_viewModeDraws;
    D3D12_GPU_VIRTUAL_ADDRESS m_viewModeMeshConstants = 0;
    std::uint64_t m_viewModeFrameSerial = ~0ull;
    bool InitializeViewModePipelines(ID3D12Device* device, unsigned int mode, DXGI_FORMAT colorFormat, DXGI_FORMAT depthFormat);
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_dispatchSignature;
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_dispatchMeshSignature;

    // The selection's buffers: the frame's (m_frame), and one set per ray tracing mesh build in flight.
    struct SelectionBuffers
    {
        // Capacities in records; grown from the read-back counts.
        std::uint32_t nodeCapacity = 16384;
        std::uint32_t leafCapacity = 16384;
        std::uint32_t flatCapacity = 65536;
        std::uint32_t wantedNodeCapacity = 16384;
        std::uint32_t wantedLeafCapacity = 16384;
        std::uint32_t wantedFlatCapacity = 65536;
        std::uint32_t drawCapacity = 0;
        std::uint64_t cornerCapacity = 0;

        Buffer draws;
        Buffer counters;
        // Indirect dispatch arguments: one split pass per depth, then the scatter.
        Buffer arguments;
        // The odd depths' split arguments (the even depths' and the scatter's are in `arguments`).
        Buffer oddArguments;
        Buffer nodes[2];
        Buffer leaves;
        Buffer flats;
        Buffer order;
        Buffer corners;
    };

    SelectionBuffers m_frame;

    bool EnsureBuffers(SelectionBuffers& buffers, ID3D12Device* device, DescriptorHeap& heap, std::uint32_t drawCount,
        std::uint64_t cornerEntries, std::uint64_t serial);
    void RetireBuffers(SelectionBuffers& buffers, std::uint64_t serial);
    // Buffers created while the frame records are filled by copies on the frame's own list: an upload of the uploader's would make
    // the main thread wait until the GPU has finished its queued frames.
    void RecordUploads(ID3D12GraphicsCommandList* commandList, DeferredBufferUploadBatch& batch,
        std::optional<D3D12_RESOURCE_STATES> finalState, std::uint64_t serial);
    unsigned int EnsureRecords(Mesh& mesh, ID3D12GraphicsCommandList* commandList, ID3D12Device* device, ResourceUploader& uploader,
        DescriptorHeap& heap, const float* scale, std::uint64_t serial);
    struct DrawRecord;
    struct SelectConstants;
    bool RecordSelection(ID3D12GraphicsCommandList* commandList, UploadBuffer& upload, SelectionBuffers& buffers,
        const std::vector<DrawRecord>& records, SelectConstants& select, std::uint32_t initThreads, std::uint32_t splitPasses,
        ID3D12Resource* readback, std::uint32_t readbackWords, bool staticField);

    // Ray tracing meshes.
    struct RayMesh;
    bool StartRaySelection(RayMesh& entry, ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
        ResourceUploader& uploader, UploadBuffer& upload, DescriptorHeap& heap, std::uint64_t serial);
    bool EmitRayMesh(RayMesh& entry, ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
        ResourceUploader& uploader, UploadBuffer& upload, DescriptorHeap& heap, std::uint64_t serial);
    ComputePipeline m_buildSelectInit;
    ComputePipeline m_buildSelectSplit;
    ComputePipeline m_buildEmitPatches;
    ComputePipeline m_buildEmitFlats;
    RayTracingSettings m_raySettings;
    RayTracingStatistics m_rayStatistics;
    std::unordered_map<std::uint64_t, std::unique_ptr<RayMesh>> m_rayMeshes;
    struct RetiredRayMesh
    {
        std::unique_ptr<Mesh> mesh;
        std::uint64_t serial = 0;
    };
    std::vector<RetiredRayMesh> m_retiredRayMeshes;

    std::vector<Pyramid> m_pyramids;
    std::vector<Retired> m_retired;

    struct RetiredStaging
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        std::uint64_t serial = 0;
    };

    std::vector<RetiredStaging> m_retiredStaging;

    // Statistics: counters (the first 32 words) and two timestamps per frame slot.
    static constexpr unsigned int ReadbackSlots = 2;
    // Timestamps per frame: start, selection done, draws done.
    static constexpr unsigned int StampsPerSlot = 3;
    static constexpr std::uint32_t ReadbackWords = 32;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_readback[ReadbackSlots];
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_queries;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_timestampReadback;
    std::uint64_t m_timestampFrequency = 0;
    struct Pending
    {
        bool valid = false;
        std::uint64_t frameSerial = 0;
        std::uint32_t draws = 0;
        std::uint32_t baseTriangles = 0;
        // What the frame's selection saw (camera, draws and their transforms, materials' relief): the guard holds still
        // while it does not change.
        std::uint64_t viewHash = 0;
    };
    Pending m_pending[ReadbackSlots];

    // Quality guard state: the last GuardWindow frames' costs (m_guardSamples since the last step), frames under budget in
    // a row.
    static constexpr std::uint32_t GuardWindow = 8;
    std::array<double, GuardWindow> m_guardCosts{};
    std::array<double, GuardWindow> m_guardDrawCosts{};
    std::uint32_t m_guardSamples = 0;
    std::uint32_t m_framesUnder = 0;
    // The guard's step: 0 is the project's quality; each step coarsens T_px by GuardStep (up to 12 px), then A_geo.
    std::uint32_t m_guardLevel = 0;
    // Steps measured over budget since the view last changed (bit = step): the guard does not step back into them until
    // something in the view changes, so a still view settles instead of alternating between two steps.
    std::uint64_t m_guardRejected = 0;
    std::uint64_t m_guardViewHash = 0;
    std::uint64_t m_statisticsViewHash = 0;
    // Frames since the view last changed.
    std::uint32_t m_guardStillFrames = 0;
    float m_guardScale = 1.0f;
    float m_guardRangeScale = 1.0f;
};
