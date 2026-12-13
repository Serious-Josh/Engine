#pragma once

#include "Renderer/Buffer.h"
#include "Renderer/MeshClusters.h"
#include "Renderer/VertexLayout.h"

#include "Math/Vector3.h"
#include "assets/MeshMetadata.h"
#include "assets/MeshWind.h"
#include <span>
#include <optional>

#include <d3d12.h>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

class DescriptorHeap;
struct MeshDisplacementAdjacency;
struct Vertex;

struct MeshBounds
{
    Vector3 min{};
    Vector3 max{};

    bool valid = false;
};

struct RayClusters;

class Mesh
{
    public:
    Mesh() = default;

    Mesh(const Mesh&) = delete;
    Mesh& operator=(const Mesh&) = delete;

    bool Initialize(
        ID3D12Device* device,
        ResourceUploader& uploader,
        DescriptorHeap& descriptorHeap,
        const void* vertices,
        size_t vertexCount,
        const VertexLayout& layout);
    bool Initialize(
        ID3D12Device* device,
        ResourceUploader& uploader,
        DescriptorHeap& descriptorHeap,
        const void* vertices,
        size_t vertexCount,
        const VertexLayout& layout,
        const unsigned int* indices,
        size_t indexCount,
        const std::vector<std::uint32_t>* precomputedSilhouetteEdges = nullptr);

    // The silhouette edge flags Initialize uploads (see GetSilhouetteEdgeDescriptorIndex); empty when no edge qualifies.
    // CPU only and thread-safe, so preparation jobs compute it off the main thread and pass it to Initialize
    // (mesh loading P2: hundreds of milliseconds for a million-vertex mesh).
    static std::vector<std::uint32_t> CalculateSilhouetteEdges(const void* vertices, size_t vertexCount,
        const VertexLayout& layout, const unsigned int* indices, size_t indexCount);

    bool InitializeGPUWritable(
        ID3D12Device* device,
        DescriptorHeap& descriptorHeap,
        const VertexLayout& layout,
        size_t vertexCapacity,
        size_t indexCapacity,
        const MeshBounds& bounds);

    bool SetGPUGeneratedGeometryCounts(
        size_t vertexCount,
        size_t indexCount);

    // Empty mesh only. Bounds must enclose the seed and all future GPU output.
    // Seed vertices must match the GPU-written Vertex ABI (48-byte stride).
    bool InitializeGPUWritableSeeded(
        ID3D12Device* device,
        ResourceUploader& uploader,
        DescriptorHeap& descriptorHeap,
        const VertexLayout& layout,
        const void* vertices,
        size_t vertexCount,
        const unsigned int* indices,
        size_t indexCount,
        size_t vertexCapacity,
        size_t indexCapacity,
        const MeshBounds& bounds);

    bool ReplaceGeometry(
        ID3D12Device* device,
        ResourceUploader& uploader,
        DescriptorHeap& descriptorHeap,
        const void* vertices,
        size_t vertexCount,
        const unsigned int* indices,
        size_t indexCount);

    void Shutdown();
    void Bind(ID3D12GraphicsCommandList* commandList) const;

    size_t GetVertexCount() const;
    size_t GetIndexCount() const;
    bool IsIndexed() const;

    D3D12_GPU_VIRTUAL_ADDRESS GetVertexBufferAddress() const;
    D3D12_GPU_VIRTUAL_ADDRESS GetIndexBufferAddress() const;

    UINT GetVertexStride() const;
    DXGI_FORMAT GetIndexFormat() const;
    const VertexLayout& GetVertexLayout() const;

    unsigned int GetVertexBufferDescriptorIndex() const;
    unsigned int GetIndexBufferDescriptorIndex() const;

    // Silhouette parallax occlusion mapping: a raw buffer of one uint per triangle whose bits 0, 1 and 2 mark the edges
    // (vertex 0 to 1, 1 to 2, 2 to 0) at which the surface ends or turns sharply, so the relief may cut the outline
    // there (SurfaceDetailSilhouette.hlsli). UINT_MAX for a mesh with no such edge, without indices or GPU-written.
    unsigned int GetSilhouetteEdgeDescriptorIndex() const;
    // Threads (minimum-width widening): a raw buffer of four floats per vertex (unit direction out from the tube's centre
    // line, then the radius) that Triangle.hlsl's vertex shader reads to keep a distant thread about a pixel wide. Only Thread
    // Set cells have one, so it also marks a mesh as a cell (the geometry pass culls cells to the view). Returns whether the
    // buffer was made; UINT_MAX descriptor without it.
    bool InitializeThreadWidening(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
        const float* widening, size_t floatCount);
    unsigned int GetThreadWideningDescriptorIndex() const;
    bool IsThreadCell() const { return GetThreadWideningDescriptorIndex() != UINT_MAX; }

    // Vertex colours: a raw buffer of one RGBA8 value per vertex (ImportedMesh::vertexColors) beside the vertex buffer, only on
    // meshes with colours. Call after Initialize. Returns whether the buffer was made; UINT_MAX descriptor (white) without it.
    bool InitializeVertexColors(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
        const std::uint32_t* colors, size_t colorCount);
    unsigned int GetVertexColorDescriptorIndex() const;

    // Foliage: a raw buffer of one MeshLevelMorph per vertex, how this level turns into the next coarser one
    // (MeshLevelBlend.hlsli). Call after Initialize. UINT_MAX descriptor without it.
    bool InitializeLevelMorph(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
        const void* morph, size_t byteCount);
    unsigned int GetLevelMorphDescriptorIndex() const;

    // Foliage wind (build/wind/RC_Brief.md): the mesh's wind profile and options (MeshWindParameters, the same on every level
    // of a mesh) and how far, in mesh units, its wind poses may move a vertex from where it rests (GetRenderBounds encloses
    // that). Set by the asset catalog on the full-detail mesh and each level.
    void SetWind(const MeshWindParameters& parameters, float reach);
    const MeshWindParameters& GetWindParameters() const noexcept { return m_wind; }
    // Foliage wind: the trunk the full-detail geometry shows (mesh units): its radius at the base, where the mesh's bottom is
    // and its height. Radius 0 where the bottom is no trunk (a bush's leaves, a card, a mesh of leaves only).
    struct WindTrunk
    {
        float radius = 0.0f;
        float bottom = 0.0f;
        float height = 0.0f;
    };
    void SetWindTrunk(const WindTrunk& trunk) noexcept { m_windTrunk = trunk; }
    const WindTrunk& GetWindTrunk() const noexcept { return m_windTrunk; }
    bool HasWind() const noexcept { return m_wind.profile != MeshWindProfile::None; }
    float GetWindReach() const noexcept { return m_windReach; }
    // A raw buffer of one RGBA8 wind value per vertex (MeshWind.h), on meshes whose profile deforms. Call after Initialize.
    bool InitializeWindStream(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
        const std::uint32_t* stream, size_t count);
    unsigned int GetWindStreamDescriptorIndex() const;
    // Threads sway (W9): a Thread Set cell's spans, WindSpanFloats floats each (ThreadMeshGenerator's PackWindSpan), which the
    // CPU turns into each frame's mode amplitudes (WindSway). Empty for every other mesh.
    void SetThreadWindSpans(std::vector<float> spans) { m_threadWindSpans = std::move(spans); }
    const std::vector<float>& GetThreadWindSpans() const noexcept
    {
        return m_windSource ? m_windSource->m_threadWindSpans : m_threadWindSpans;
    }

    // Wind poses: a mesh whose vertices the GPU writes every frame (WindPass) from a source mesh's (a level or full-detail
    // mesh with a wind stream), drawn and traced in its place. It has its own vertices (PackedVertex), their positions a
    // frame ago (three floats each, for exact motion vectors) and, where the source has a level morph, its own morph whose
    // leaf centres move with the leaves. Indices, colours, slots, silhouette edges and metadata are the source's: the source
    // must outlive the pose. Bounds are the source's grown by its wind reach. No clusters: poses draw with the vertex shader.
    // `adopted`: a source without wind of its own (a split plant's part, WindSway) bends with this wind and reach instead.
    bool InitializeWindPose(ID3D12Device* device, DescriptorHeap& descriptorHeap, const Mesh& source,
        const MeshWindParameters* adopted = nullptr, float adoptedReach = 0.0f);
    bool IsWindPose() const noexcept { return m_windSource != nullptr; }
    const Mesh* GetWindSource() const noexcept { return m_windSource; }
    // The positions a frame ago (raw SRV), or UINT_MAX for every other mesh.
    unsigned int GetWindPreviousDescriptorIndex() const;
    struct WindPoseTargets
    {
        unsigned int vertices = UINT_MAX;
        unsigned int previous = UINT_MAX;
        unsigned int morph = UINT_MAX;
    };
    WindPoseTargets GetWindPoseTargets() const;
    // Around the GPU writes of one frame (buffers decay to COMMON between submissions): to UAV, then readable as vertices,
    // by shaders and by acceleration structure builds.
    void BeginWindPoseWrites(ID3D12GraphicsCommandList* commandList);
    void EndWindPoseWrites(ID3D12GraphicsCommandList* commandList);

    // Foliage wind with Mega Geometry: a pose of a source with ray clusters keeps its moved positions in cluster order too
    // (three floats per cluster vertex, gathered after each deform, WindPass), so its BLAS is built again from clusters
    // (CLAS) instead of refit. `corners` is the clusters' local indices on the GPU; `keep` holds what that address lives in.
    bool InitializeWindClusters(ID3D12Device* device, DescriptorHeap& descriptorHeap, std::shared_ptr<const RayClusters> clusters,
        D3D12_GPU_VIRTUAL_ADDRESS corners, std::shared_ptr<const void> keep);
    struct WindClusterInputs
    {
        const RayClusters* clusters = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS positions = 0;
        D3D12_GPU_VIRTUAL_ADDRESS corners = 0;
    };
    // Set once the positions were gathered (SetWindClustersReady); a pose with clusters waits for it before its BLAS is built.
    bool HasWindClusters() const noexcept { return m_windClusters != nullptr; }
    bool AreWindClustersReady() const noexcept { return m_windClustersReady; }
    void SetWindClustersReady() noexcept { m_windClustersReady = m_windClusters != nullptr; }
    WindClusterInputs GetWindClusterInputs() const;
    unsigned int GetWindClusterPositionsUAV() const { return m_windClusterPositions.GetUAVDescriptorIndex(); }
    void BeginWindClusterWrites(ID3D12GraphicsCommandList* commandList);
    void EndWindClusterWrites(ID3D12GraphicsCommandList* commandList);

    // Levels of detail: a coarser level is a Mesh of its own, owned by the full-detail one, with the same material slots.
    // Levels go from finer to coarser and their errors (the largest distance to the full-detail surface, in mesh units)
    // never decrease.
    void AddLevel(std::unique_ptr<Mesh> level, float error);
    std::size_t GetLevelCount() const noexcept { return m_levels.size(); }
    const Mesh& GetLevel(std::size_t index) const { return *m_levels[index].mesh; }
    float GetLevelError(std::size_t index) const { return m_levels[index].error; }
    // Unique among all levels ever made (a Mesh address may be reused); 0 for a mesh that is no level.
    std::uint64_t GetLevelID() const noexcept { return m_levelID; }
    // Memory expansion phase C (warm cache accounting): the bytes of this mesh's buffers and its coarser levels'.
    std::uint64_t GetGPUBytes() const;

    // A level's material slot per triangle, read by ray hits. Only a level that uses other slots than 0 has one (UINT_MAX).
    bool InitializeTriangleSlots(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
        const std::vector<std::uint32_t>& slots);
    unsigned int GetTriangleSlotDescriptorIndex() const;

    // Mesh shaders. Call after Initialize. A draw without a range has no clusters.
    bool InitializeClusters(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
        MeshClusters clusters);
    unsigned int GetClusterDescriptorIndex() const;
    const MeshClusters::Range* FindClusters(std::uint32_t firstIndex) const;

    // Close-range displacement: the level 0 CPU geometry a displaced draw builds this mesh's triangle records from
    // (DisplacementMeshData.h), kept alive by `owner` (the asset catalog's prepared geometry). Unset on GPU-written meshes.
    struct DisplacementSource
    {
        std::shared_ptr<const void> owner;
        const Vertex* vertices = nullptr;
        std::size_t vertexCount = 0;
        const std::uint32_t* indices = nullptr;
        std::size_t indexCount = 0;
        const MeshDisplacementAdjacency* adjacency = nullptr;
    };
    void SetDisplacementSource(DisplacementSource source);

    // Close-range displacement (§5.10): a static ray tracing mesh. Its vertices are 32 bytes, a PackedVertex and the
    // height g its point represents (the residual march's reference at a ray hit). The acceleration structure is built
    // from this mesh's own index buffer; instance records read GetRayRecordIndexDescriptorIndex's, which holds the same
    // triangles except that the base triangles the displaced leaves replace are real there (raster identities name them)
    // and degenerate in the acceleration structure's. The base part is uploaded here; the leaves are written on the GPU.
    struct DisplacedRayTracingSeed
    {
        // baseVertexCount 32-byte vertices.
        std::span<const std::uint32_t> vertexWords;
        std::size_t baseVertexCount = 0;
        std::size_t vertexCount = 0;
        // Three per base triangle each.
        std::span<const std::uint32_t> recordIndices;
        std::span<const std::uint32_t> structureIndices;
        std::size_t indexCount = 0;
        // One per base triangle.
        std::span<const std::uint32_t> slots;
        MeshBounds bounds;
    };
    bool InitializeDisplacedRayTracing(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
        const DisplacedRayTracingSeed& seed);
    bool IsDisplacedRayTracing() const noexcept { return m_rayRecordIndices.GetResource() != nullptr; }
    // UINT_MAX for every other mesh.
    unsigned int GetRayRecordIndexDescriptorIndex() const;
    // The raw UAVs the leaves are written through.
    struct DisplacedRayTracingTargets
    {
        unsigned int vertices = UINT_MAX;
        unsigned int recordIndices = UINT_MAX;
        unsigned int structureIndices = UINT_MAX;
        unsigned int slots = UINT_MAX;
    };
    DisplacedRayTracingTargets GetDisplacedRayTracingTargets() const;
    // Around the GPU writes (the seed upload's submission left the buffers in COMMON): to UAV, then readable.
    void BeginDisplacedRayTracingWrites(ID3D12GraphicsCommandList* commandList);
    void EndDisplacedRayTracingWrites(ID3D12GraphicsCommandList* commandList);
    bool HasDisplacementSource() const noexcept { return m_displacementSource.adjacency != nullptr; }
    const Vertex* GetDisplacementSourceVertices() const noexcept { return m_displacementSource.vertices; }
    std::size_t GetDisplacementSourceVertexCount() const noexcept { return m_displacementSource.vertexCount; }
    const std::uint32_t* GetDisplacementSourceIndices() const noexcept { return m_displacementSource.indices; }
    std::size_t GetDisplacementSourceIndexCount() const noexcept { return m_displacementSource.indexCount; }
    // The triangle records' raw SRV, built (and uploaded) on first use; UINT_MAX without a source or when the build failed.
    // scale: null for the mesh as authored, else an instance's quantised scale (DisplacementMeshData::QuantisedInstanceScale),
    // whose records keep the relief in world metres; at most MaximumScaledDisplacementRecords scales per mesh (UINT_MAX past
    // that: the draw falls back to parallax mapping).
    unsigned int EnsureDisplacementRecords(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
        const float* scale = nullptr);
    static constexpr std::size_t MaximumScaledDisplacementRecords = 64;
    // The largest UV extent (R) of any triangle in the records, which bounds the patch tree's depth; 0 before they exist.
    float GetDisplacementMaxUVExtent() const noexcept { return m_displacementMaxUVExtent; }

    // Mega Geometry: null or empty unless it is on and the mesh has clusters.
    void SetRayClusters(std::shared_ptr<const RayClusters> clusters) { m_rayClusters = std::move(clusters); }
    const RayClusters* GetRayClusters() const { return m_rayClusters.get(); }
    const std::shared_ptr<const RayClusters>& GetRayClustersShared() const { return m_rayClusters; }

    unsigned int GetVertexBufferUAVDescriptorIndex() const;
    unsigned int GetIndexBufferUAVDescriptorIndex() const;

    ID3D12Resource* GetVertexBufferResource() const;
    ID3D12Resource* GetIndexBufferResource() const;
    // Shared mesh buffers (MeshArena.h): hold it to keep the vertices and indices in place after the mesh lets them go,
    // where holding the resources would not.
    struct GeometryLease
    {
        std::shared_ptr<const BLASMemoryAllocation> vertices;
        std::shared_ptr<const BLASMemoryAllocation> indices;
    };
    GeometryLease GetGeometryLease() const { return {m_vertexBuffer.GetMeshRange(), m_indexBuffer.GetMeshRange()}; }
    D3D12_RESOURCE_STATES GetVertexBufferState() const;
    D3D12_RESOURCE_STATES GetIndexBufferState() const;

    // Only valid when the command list containing the transitions was discarded.
    void RestoreBufferStatesAfterAbort(
        D3D12_RESOURCE_STATES vertexState,
        D3D12_RESOURCE_STATES indexState)
    {
        m_vertexBuffer.RestoreStateAfterAbort(vertexState);
        m_indexBuffer.RestoreStateAfterAbort(indexState);
    }

    void TransitionVertexBuffer(
        ID3D12GraphicsCommandList* commandList,
        D3D12_RESOURCE_STATES newState);
    void TransitionIndexBuffer(
        ID3D12GraphicsCommandList* commandList,
        D3D12_RESOURCE_STATES newState);

    size_t GetVertexCapacity() const;
    size_t GetIndexCapacity() const;

    const MeshBounds& GetBounds() const;
    // Encloses every level: a coarser one may reach further than the full-detail one.
    MeshBounds GetRenderBounds() const;
    // Emissive mesh lights: the total triangle area in object space of a mesh initialized from CPU data (0 for GPU-written
    // geometry), for a mesh light's power estimate (MeshLights.cpp).
    double GetSurfaceArea() const noexcept
    {
        return m_surfaceArea;
    }
    // Occlusion culling C2: the views Bind sets, for indirect draw commands.
    const D3D12_VERTEX_BUFFER_VIEW& GetVertexBufferView() const { return m_vertexBufferView; }
    const D3D12_INDEX_BUFFER_VIEW& GetIndexBufferView() const { return m_indexBufferView; }

    // Metadata is shared with this Mesh, never owned by individual instances.
    // Geometry changes restore the single full-range procedural default.
    bool SetMetadata(MeshMetadata metadata, std::string& error);
    const MeshMetadata& GetMetadata() const noexcept;
    // Optimization sweep t2-03: a process-unique stamp, new with every Mesh and every metadata change, so a cache of what a
    // slot's submeshes resolve to knows its mesh's submeshes and material slots are still the ones it saw.
    std::uint64_t GetMetadataStamp() const noexcept
    {
        return m_metadataStamp;
    }

    private:
    static std::uint64_t NextMetadataStamp() noexcept;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class MarqueeSelectionVerification;
    // Memory expansion phase A census: per-level buffer sizes.
    friend class MemoryRegistryVerification;
#endif
    void ResetMetadata() noexcept;
    MeshMetadata m_defaultMetadata = DefaultMeshMetadata(0);
    std::optional<MeshMetadata> m_metadata;
    std::uint64_t m_metadataStamp = NextMetadataStamp();

    Buffer m_vertexBuffer;
    Buffer m_indexBuffer;
    Buffer m_silhouetteEdges;
    Buffer m_threadWidening;
    Buffer m_levelMorph;
    Buffer m_vertexColors;
    Buffer m_triangleSlots;
    Buffer m_clusters;
    // Foliage wind: the stream (meshes whose profile deforms), and a pose's positions a frame ago.
    Buffer m_windStream;
    Buffer m_windPrevious;
    MeshWindParameters m_wind;
    std::vector<float> m_threadWindSpans;
    float m_windReach = 0.0f;
    WindTrunk m_windTrunk;
    const Mesh* m_windSource = nullptr;
    // Foliage wind with Mega Geometry (InitializeWindClusters).
    Buffer m_windClusterPositions;
    std::shared_ptr<const RayClusters> m_windClusters;
    std::shared_ptr<const void> m_windClusterKeep;
    D3D12_GPU_VIRTUAL_ADDRESS m_windClusterCorners = 0;
    bool m_windClustersReady = false;
    std::vector<MeshClusters::Range> m_clusterRanges;
    std::shared_ptr<const RayClusters> m_rayClusters;
    DisplacementSource m_displacementSource;
    Buffer m_rayRecordIndices;
    Buffer m_displacementRecords;
    bool m_displacementRecordsFailed = false;
    float m_displacementMaxUVExtent = 0.0f;
    // Non-uniformly or non-unit scaled instances' records, one per quantised scale.
    struct ScaledDisplacementRecords
    {
        float scale[3] = {};
        Buffer buffer;
        bool failed = false;
    };
    std::vector<std::unique_ptr<ScaledDisplacementRecords>> m_scaledDisplacementRecords;
    void ReleaseDisplacementRecords();
    // Builds and uploads one record set; returns its SRV or UINT_MAX.
    unsigned int BuildDisplacementRecords(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
        Buffer& buffer, const float* scale);

    struct Level
    {
        std::unique_ptr<Mesh> mesh;
        float error = 0.0f;
    };
    std::vector<Level> m_levels;
    std::uint64_t m_levelID = 0;

    VertexLayout m_layout;

    size_t m_vertexCount = 0;
    size_t m_indexCount = 0;
    size_t m_vertexCapacity = 0;
    size_t m_indexCapacity = 0;

    bool m_gpuWritable = false;

    D3D12_VERTEX_BUFFER_VIEW m_vertexBufferView{};

    D3D12_INDEX_BUFFER_VIEW m_indexBufferView{};

    MeshBounds m_bounds;
    double m_surfaceArea = 0.0;
};
