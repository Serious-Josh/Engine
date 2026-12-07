#pragma once

#include "Renderer/Buffer.h"
#include "Renderer/VertexLayout.h"

#include "Math/Vector3.h"
#include "assets/MeshMetadata.h"
#include <optional>

#include <d3d12.h>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <vector>

class DescriptorHeap;

struct MeshBounds
{
    Vector3 min{};
    Vector3 max{};

    bool valid = false;
};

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
    // Seed vertices must match the displacement Vertex ABI (48-byte stride).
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

    unsigned int GetVertexBufferUAVDescriptorIndex() const;
    unsigned int GetIndexBufferUAVDescriptorIndex() const;

    ID3D12Resource* GetVertexBufferResource() const;
    ID3D12Resource* GetIndexBufferResource() const;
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

    private:
#if defined(ENGINE_HAS_VERIFICATION)
    friend class MarqueeSelectionVerification;
#endif
    void ResetMetadata() noexcept;
    MeshMetadata m_defaultMetadata = DefaultMeshMetadata(0);
    std::optional<MeshMetadata> m_metadata;

    Buffer m_vertexBuffer;
    Buffer m_indexBuffer;
    Buffer m_silhouetteEdges;
    Buffer m_threadWidening;
    Buffer m_vertexColors;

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
