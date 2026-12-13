#include "Mesh.h"
#include "Debug/MemoryRegistry.h"

#include "Renderer/DescriptorHeap.h"
#include "Renderer/Displacement/DisplacementMeshData.h"
#include "Renderer/MeshDisplacementAdjacency.h"
#include "Renderer/Vertex.h"
#include "Renderer/RayTracing/RayClusters.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <vector>
#include <limits>
#include <span>
#include <string_view>
#include <cstdint>
#include <climits>
#include <type_traits>
#include <utility>

namespace
{
    // Whether vertices of this layout are `Vertex`es, which a mesh uploads as PackedVertexes.
    bool IsVertexLayout(const VertexLayout& layout)
    {
        return layout.GetStride() == sizeof(Vertex);
    }

    std::vector<PackedVertex> PackVertices(const void* vertices, size_t vertexCount)
    {
        return ::PackVertices(std::span(static_cast<const Vertex*>(vertices), vertexCount));
    }

    MeshBounds CalculateBounds(
        const void* vertices,
        size_t vertexCount,
        const VertexLayout& layout)
    {
        MeshBounds bounds{};

        if (!vertices || vertexCount == 0)
        {
            return bounds;
        }

        const size_t stride = layout.GetStride();

        if (stride == 0)
        {
            return bounds;
        }

        const VertexAttribute* positionAttritube = nullptr;

        for (const VertexAttribute& attribute : layout.GetAttributes())
        {

            if (std::string_view(attribute.semantic ? attribute.semantic : "") == "POSITION" &&
                attribute.semanticIndex == 0 && attribute.type == VertexAttributeType::Float3)
            {
                positionAttritube = &attribute;
                break;
            }
        }

        if (!positionAttritube)
        {

            return bounds;
        }

        const size_t offset = positionAttritube->offset;

        if (offset > stride || sizeof(float) * 3 > stride - offset)
        {
            return bounds;
        }

        const auto* vertexBytes = static_cast<const unsigned char*>(vertices);

        const float largest = (std::numeric_limits<float>::max)();

        bounds.min = Vector3{largest, largest, largest};
        bounds.max = Vector3{-largest, -largest, -largest};

        for (size_t i = 0; i < vertexCount; ++i)
        {
            float position[3];

            std::memcpy(position, vertexBytes + i * stride + offset, sizeof(position));

            if (!std::isfinite(position[0]) || !std::isfinite(position[1]) || !std::isfinite(position[2]))
            {
                return MeshBounds{};
            }

            bounds.min.x = (std::min)(bounds.min.x, position[0]);
            bounds.min.y = (std::min)(bounds.min.y, position[1]);

            bounds.min.z = (std::min)(bounds.min.z, position[2]);

            bounds.max.x = (std::max)(bounds.max.x, position[0]);
            bounds.max.y = (std::max)(bounds.max.y, position[1]);
            bounds.max.z = (std::max)(bounds.max.z, position[2]);
        }

        bounds.valid = true;
        return bounds;
    }

    // Emissive mesh lights (MeshLights.cpp): the mesh's total triangle area in object space (indexed when indices are given),
    // from the same float3 POSITION the bounds read; 0 without one.
    double CalculateSurfaceArea(
        const void* vertices,
        size_t vertexCount,
        const VertexLayout& layout,
        const unsigned int* indices,
        size_t indexCount)
    {
        const size_t stride = layout.GetStride();

        if (!vertices || vertexCount == 0 || stride == 0)
        {
            return 0.0;
        }

        const VertexAttribute* positionAttribute = nullptr;

        for (const VertexAttribute& attribute : layout.GetAttributes())
        {
            if (std::string_view(attribute.semantic ? attribute.semantic : "") == "POSITION" &&
                attribute.semanticIndex == 0 && attribute.type == VertexAttributeType::Float3)
            {
                positionAttribute = &attribute;
                break;
            }
        }

        if (!positionAttribute || positionAttribute->offset > stride ||
            sizeof(float) * 3 > stride - positionAttribute->offset)
        {
            return 0.0;
        }

        const auto* vertexBytes = static_cast<const unsigned char*>(vertices);
        const auto position = [&](size_t vertex, double (&value)[3])
        {
            float stored[3];
            std::memcpy(stored, vertexBytes + vertex * stride + positionAttribute->offset, sizeof(stored));
            value[0] = stored[0];
            value[1] = stored[1];
            value[2] = stored[2];
        };
        const size_t corners = indices ? indexCount : vertexCount;
        double area = 0.0;

        for (size_t corner = 0; corner + 2 < corners; corner += 3)
        {
            const size_t a = indices ? indices[corner] : corner;
            const size_t b = indices ? indices[corner + 1] : corner + 1;
            const size_t c = indices ? indices[corner + 2] : corner + 2;

            if (a >= vertexCount || b >= vertexCount || c >= vertexCount)
            {
                continue;
            }

            double p0[3];
            double p1[3];
            double p2[3];
            position(a, p0);
            position(b, p1);
            position(c, p2);
            const double e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
            const double e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
            const double cross[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
                e1[0] * e2[1] - e1[1] * e2[0]};
            const double doubled = std::sqrt(cross[0] * cross[0] + cross[1] * cross[1] + cross[2] * cross[2]);
            area += std::isfinite(doubled) ? 0.5 * doubled : 0.0;
        }

        return area;
    }

    // Two faces that meet at an edge at more than this angle (30 degrees) form a sharp edge.
    constexpr float SilhouetteSharpEdgeCosine = 0.866f;

    // Per triangle, bits 0, 1 and 2 for its edges (vertex 0 to 1, 1 to 2, 2 to 0) where the surface ends (no other
    // triangle shares the edge) or turns sharply (the one other triangle there meets it at more than 30 degrees), such as
    // the outline of a plane or the corners of a box. Edges are matched by position, so a UV seam or a normal split on a
    // smooth or flat surface is no edge here: a floor tiled several times over one quad, a sphere's seam or the shared
    // diagonal of a quad never clip. An edge three or more triangles share is left unmarked. Empty when no edge qualifies
    // or the data cannot be read.
    std::vector<std::uint32_t> CalculateSilhouetteEdges(const void* vertices, size_t vertexCount,
        const VertexLayout& layout, const unsigned int* indices, size_t indexCount, const MeshBounds& bounds)
    {
        const size_t stride = layout.GetStride();
        const VertexAttribute* positionAttribute = nullptr;

        for (const VertexAttribute& attribute : layout.GetAttributes())
        {
            if (std::string_view(attribute.semantic ? attribute.semantic : "") == "POSITION" &&
                attribute.semanticIndex == 0 && attribute.type == VertexAttributeType::Float3)
            {
                positionAttribute = &attribute;
                break;
            }
        }

        if (!vertices || !indices || indexCount < 3 || indexCount % 3 != 0 || stride == 0 || !positionAttribute ||
            !bounds.valid || positionAttribute->offset > stride || sizeof(float) * 3 > stride - positionAttribute->offset)
        {
            return {};
        }

        const auto* vertexBytes = static_cast<const unsigned char*>(vertices);
        const auto position = [&](unsigned int index)
        {
            float value[3];
            std::memcpy(value, vertexBytes + static_cast<size_t>(index) * stride + positionAttribute->offset,
                sizeof(value));
            return Vector3{value[0], value[1], value[2]};
        };

        for (size_t i = 0; i < indexCount; ++i)
        {
            if (indices[i] >= vertexCount)
            {
                return {};
            }
        }

        // Positions closer than a millionth of the mesh's size are one point (split vertices of a box corner). Points are
        // numbered by sorting the vertices' quantized positions; sorted arrays instead of hash maps keep this fast enough
        // for the preparation of meshes with millions of triangles (mesh loading P3).
        const Vector3 extent = bounds.max - bounds.min;
        const float cell = (std::max)((std::max)(extent.x, extent.y), (std::max)(extent.z, 1.0e-6f)) * 1.0e-6f;
        const auto quantize = [&](float value)
        {
            return static_cast<std::uint64_t>(static_cast<std::int64_t>(std::llround(value / cell)) & 0x1FFFFF);
        };

        std::vector<std::pair<std::uint64_t, std::uint32_t>> vertexKeys(vertexCount);

        for (size_t vertex = 0; vertex < vertexCount; ++vertex)
        {
            const Vector3 p = position(static_cast<unsigned int>(vertex));
            vertexKeys[vertex] = {quantize(p.x) | (quantize(p.y) << 21) | (quantize(p.z) << 42),
                static_cast<std::uint32_t>(vertex)};
        }

        std::sort(vertexKeys.begin(), vertexKeys.end());
        std::vector<std::uint32_t> pointOfVertex(vertexCount);
        std::uint32_t points = 0;

        for (size_t i = 0; i < vertexKeys.size(); ++i)
        {
            points += i > 0 && vertexKeys[i].first != vertexKeys[i - 1].first ? 1u : 0u;
            pointOfVertex[vertexKeys[i].second] = points;
        }

        vertexKeys = {};

        // Each edge use as (edge key by its two points, triangle * 3 + edge). Sorted, the uses of one edge are adjacent and
        // in triangle order, so the first two are the first two triangles using it.
        const size_t triangleCount = indexCount / 3;
        std::vector<Vector3> faceNormals(triangleCount);
        std::vector<std::pair<std::uint64_t, std::uint32_t>> edgeUses;
        edgeUses.reserve(indexCount);

        for (size_t triangle = 0; triangle < triangleCount; ++triangle)
        {
            const unsigned int* corner = indices + triangle * 3;
            const Vector3 a = position(corner[0]);
            const Vector3 b = position(corner[1]);
            const Vector3 c = position(corner[2]);
            faceNormals[triangle] = Vector3::Cross(b - a, c - a).Normalized();

            for (std::uint32_t edge = 0; edge < 3; ++edge)
            {
                const std::uint32_t from = pointOfVertex[corner[edge]];
                const std::uint32_t to = pointOfVertex[corner[(edge + 1) % 3]];

                if (from != to)
                {
                    const std::uint64_t key = (static_cast<std::uint64_t>((std::min)(from, to)) << 32) | (std::max)(from, to);
                    edgeUses.emplace_back(key, static_cast<std::uint32_t>(triangle * 3 + edge));
                }
            }
        }

        std::sort(edgeUses.begin(), edgeUses.end());
        std::vector<std::uint32_t> flags(triangleCount, 0u);
        bool any = false;

        for (size_t begin = 0; begin < edgeUses.size();)
        {
            size_t end = begin + 1;

            while (end < edgeUses.size() && edgeUses[end].first == edgeUses[begin].first)
            {
                ++end;
            }

            const size_t count = end - begin;
            const std::uint32_t first = edgeUses[begin].second;
            bool sharp = count == 1;

            if (count == 2)
            {
                sharp = Vector3::Dot(faceNormals[first / 3], faceNormals[edgeUses[begin + 1].second / 3]) <
                    SilhouetteSharpEdgeCosine;
            }

            if (sharp)
            {
                flags[first / 3] |= 1u << (first % 3);

                if (count == 2)
                {
                    const std::uint32_t second = edgeUses[begin + 1].second;
                    flags[second / 3] |= 1u << (second % 3);
                }

                any = true;
            }

            begin = end;
        }

        return any ? flags : std::vector<std::uint32_t>{};
    }
}

bool Mesh::Initialize(

    ID3D12Device* device,
    ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap,
    const void* vertices,
    size_t vertexCount,
    const VertexLayout& layout)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    const bool packs = IsVertexLayout(layout);
    const std::vector<PackedVertex> packed = packs && vertices ? PackVertices(vertices, vertexCount) : std::vector<PackedVertex>{};
    m_layout = packs ? CreatePackedVertexLayout() : layout;
    m_vertexCount = vertexCount;
    ResetMetadata();

    m_bounds = CalculateBounds(vertices, vertexCount, layout);
    m_surfaceArea = CalculateSurfaceArea(vertices, vertexCount, layout, nullptr, 0);

    const D3D12_RESOURCE_STATES vertexState =
        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    const size_t vertexBytes = vertexCount * m_layout.GetStride();

    if (!m_vertexBuffer.Initialize(device, uploader, packs ? packed.data() : vertices, vertexBytes, vertexState, true))
    {
        return false;
    }

    if (!m_vertexBuffer.CreateRawSRV(device, descriptorHeap))
    {
        Shutdown();

        return false;
    }

    m_vertexBufferView.BufferLocation = m_vertexBuffer.GetGPUAddress();

    m_vertexBufferView.StrideInBytes = static_cast<UINT>(m_layout.GetStride());

    m_vertexBufferView.SizeInBytes = static_cast<UINT>(vertexBytes);

    return true;
}

bool Mesh::Initialize(
    ID3D12Device* device,
    ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap,
    const void* vertices,
    size_t vertexCount,
    const VertexLayout& layout,
    const unsigned int* indices,
    size_t indexCount,
    const std::vector<std::uint32_t>* precomputedSilhouetteEdges)
{
    if (!indices || indexCount == 0)
    {
        return false;
    }

    if (!Initialize(device, uploader, descriptorHeap, vertices, vertexCount, layout))
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    const D3D12_RESOURCE_STATES indexState =
        D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    if (!m_indexBuffer.Initialize(device, uploader, indices, indexCount * sizeof(unsigned int), indexState, true))
    {
        Shutdown();

        return false;
    }

    if (!m_indexBuffer.CreateRawSRV(device, descriptorHeap))
    {
        Shutdown();
        return false;
    }

    m_indexCount = indexCount;
    ResetMetadata();
    m_surfaceArea = CalculateSurfaceArea(vertices, vertexCount, layout, indices, indexCount);

    m_indexBufferView.BufferLocation = m_indexBuffer.GetGPUAddress();
    m_indexBufferView.SizeInBytes = static_cast<UINT>(indexCount * sizeof(unsigned int));

    m_indexBufferView.Format = DXGI_FORMAT_R32_UINT;

    // Without its silhouette edges the mesh still renders; parallax materials then keep its straight outline.
    const std::vector<std::uint32_t> silhouetteEdges = precomputedSilhouetteEdges ? *precomputedSilhouetteEdges :
        ::CalculateSilhouetteEdges(vertices, vertexCount, layout, indices, indexCount, m_bounds);

    if (!silhouetteEdges.empty() &&
        (!m_silhouetteEdges.Initialize(device, uploader, silhouetteEdges.data(),
            silhouetteEdges.size() * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true) ||
         !m_silhouetteEdges.CreateRawSRV(device, descriptorHeap)))
    {
        m_silhouetteEdges.Shutdown();
    }

    return true;
}

std::vector<std::uint32_t> Mesh::CalculateSilhouetteEdges(const void* vertices, size_t vertexCount,
    const VertexLayout& layout, const unsigned int* indices, size_t indexCount)
{
    return ::CalculateSilhouetteEdges(vertices, vertexCount, layout, indices, indexCount,
        CalculateBounds(vertices, vertexCount, layout));
}

bool Mesh::InitializeGPUWritable(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    const VertexLayout& layout,
    size_t vertexCapacity,
    size_t indexCapacity,
    const MeshBounds& bounds)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    const VertexLayout gpuLayout = IsVertexLayout(layout) ? CreatePackedVertexLayout() : layout;
    const size_t stride = gpuLayout.GetStride();

    if (!device ||
        stride == 0 ||
        stride > UINT_MAX ||
        vertexCapacity == 0)
    {
        return false;
    }

    if (indexCapacity == 0 ||
        vertexCapacity > UINT_MAX / stride ||
        indexCapacity > UINT_MAX / sizeof(unsigned int) ||
        (vertexCapacity * stride) % sizeof(std::uint32_t) != 0)
    {
        return false;
    }

    if (!bounds.valid ||
        !std::isfinite(bounds.min.x) ||
        !std::isfinite(bounds.min.y) ||
        !std::isfinite(bounds.min.z))
    {
        return false;
    }

    if (!std::isfinite(bounds.max.x) ||
        !std::isfinite(bounds.max.y) ||
        !std::isfinite(bounds.max.z) ||
        bounds.min.x > bounds.max.x)
    {
        return false;
    }

    if (bounds.min.y > bounds.max.y ||
        bounds.min.z > bounds.max.z ||
        m_vertexBuffer.GetResource() ||
        m_indexBuffer.GetResource())
    {
        return false;
    }

    const size_t vertexBytes = vertexCapacity * stride;
    const size_t indexBytes = indexCapacity * sizeof(unsigned int);

    Buffer vertices;
    Buffer indices;

    if (!vertices.InitializeGPUWritable(device, vertexBytes) || !vertices.CreateRawSRV(device, descriptorHeap) ||

        !vertices.CreateRawUAV(device, descriptorHeap) || !indices.InitializeGPUWritable(device, indexBytes) ||
        !indices.CreateRawSRV(device, descriptorHeap) || !indices.CreateRawUAV(device, descriptorHeap))
    {
        vertices.Shutdown();
        indices.Shutdown();
        return false;
    }

    m_vertexBuffer = std::move(vertices);
    m_indexBuffer = std::move(indices);

    m_layout = gpuLayout;
    m_bounds = bounds;

    m_vertexCapacity = vertexCapacity;
    m_indexCapacity = indexCapacity;

    m_gpuWritable = true;

    // No generated geometry exists yet.
    m_vertexCount = 0;
    m_indexCount = 0;
    ResetMetadata();

    m_vertexBufferView = {};
    m_vertexBufferView.BufferLocation = m_vertexBuffer.GetGPUAddress();
    m_vertexBufferView.StrideInBytes = static_cast<UINT>(stride);
    m_vertexBufferView.SizeInBytes = static_cast<UINT>(vertexBytes);

    m_indexBufferView = {};
    m_indexBufferView.BufferLocation = m_indexBuffer.GetGPUAddress();
    m_indexBufferView.SizeInBytes = static_cast<UINT>(indexBytes);
    m_indexBufferView.Format = DXGI_FORMAT_R32_UINT;

    return true;
}

bool Mesh::InitializeGPUWritableSeeded(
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
    const MeshBounds& bounds)
{
    static_assert(sizeof(unsigned int) == sizeof(std::uint32_t));

    if (!device ||
        !vertices ||
        !indices ||
        vertexCount == 0)
    {
        return false;
    }

    if (indexCount == 0 ||
        indexCount % 3 != 0 ||
        vertexCount > vertexCapacity ||
        indexCount > indexCapacity)
    {
        return false;
    }

    if (vertexCapacity > UINT_MAX / sizeof(Vertex) ||
        indexCapacity > UINT_MAX / sizeof(unsigned int) ||
        vertexCapacity > (std::numeric_limits<size_t>::max)() / sizeof(Vertex) ||
        indexCapacity > (std::numeric_limits<size_t>::max)() / sizeof(unsigned int))
    {
        return false;
    }

    if (m_vertexBuffer.GetResource() ||
        m_indexBuffer.GetResource() ||
        !bounds.valid ||
        !std::isfinite(bounds.min.x))
    {
        return false;
    }

    if (!std::isfinite(bounds.min.y) ||
        !std::isfinite(bounds.min.z) ||
        !std::isfinite(bounds.max.x) ||
        !std::isfinite(bounds.max.y))
    {
        return false;
    }

    if (!std::isfinite(bounds.max.z) ||
        bounds.min.x > bounds.max.x ||
        bounds.min.y > bounds.max.y ||
        bounds.min.z > bounds.max.z)
    {
        return false;
    }

    const VertexLayout expectedLayout = CreateVertexLayout();
    const auto& attributes = layout.GetAttributes();
    const auto& expectedAttributes = expectedLayout.GetAttributes();

    if (layout.GetStride() != sizeof(Vertex) || attributes.size() != expectedAttributes.size())
    {
        return false;
    }

    for (size_t i = 0; i < attributes.size(); ++i)
    {
        const auto& attribute = attributes[i];

        const auto& expected = expectedAttributes[i];

        if (!attribute.semantic ||
            std::strcmp(attribute.semantic, expected.semantic) != 0 ||
            attribute.semanticIndex != expected.semanticIndex ||
            attribute.type != expected.type)
        {
            return false;
        }

        if (attribute.offset != expected.offset)
        {
            return false;
        }
    }

    const MeshBounds seedBounds = CalculateBounds(vertices, vertexCount, layout);

    if (!seedBounds.valid ||
        seedBounds.min.x < bounds.min.x ||
        seedBounds.min.y < bounds.min.y ||
        seedBounds.min.z < bounds.min.z)
    {
        return false;
    }

    if (seedBounds.max.x > bounds.max.x ||
        seedBounds.max.y > bounds.max.y ||
        seedBounds.max.z > bounds.max.z)
    {
        return false;
    }

    for (size_t i = 0; i < indexCount; ++i)
    {
        if (indices[i] >= vertexCount)
        {
            return false;
        }
    }

    constexpr D3D12_RESOURCE_STATES vertexState =

        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    constexpr D3D12_RESOURCE_STATES indexState =
        D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    Buffer seededVertices;
    Buffer seededIndices;

    const std::vector<PackedVertex> packed = PackVertices(vertices, vertexCount);

    if (!seededVertices.InitializeGPUWritableSeeded(device, uploader, packed.data(), vertexCount * sizeof(PackedVertex),
                                                    vertexCapacity * sizeof(PackedVertex), vertexState) ||

        !seededIndices.InitializeGPUWritableSeeded(device, uploader, indices, indexCount * sizeof(unsigned int),
                                                   indexCapacity * sizeof(unsigned int), indexState) ||
        !seededVertices.CreateRawSRV(device, descriptorHeap) || !seededVertices.CreateRawUAV(device, descriptorHeap) ||
        !seededIndices.CreateRawSRV(device, descriptorHeap) || !seededIndices.CreateRawUAV(device, descriptorHeap))
    {
        seededVertices.Shutdown();
        seededIndices.Shutdown();
        return false;
    }

    m_vertexBuffer = std::move(seededVertices);
    m_indexBuffer = std::move(seededIndices);
    m_layout = CreatePackedVertexLayout();
    m_bounds = bounds;

    m_vertexCapacity = vertexCapacity;
    m_indexCapacity = indexCapacity;
    m_gpuWritable = true;
    // Both synchronous uploads and all descriptor allocations have succeeded.

    m_vertexCount = vertexCount;
    m_indexCount = indexCount;
    ResetMetadata();
    m_vertexBufferView = {};
    m_vertexBufferView.BufferLocation = m_vertexBuffer.GetGPUAddress();

    m_vertexBufferView.StrideInBytes = static_cast<UINT>(sizeof(PackedVertex));
    m_vertexBufferView.SizeInBytes = static_cast<UINT>(vertexCount * sizeof(PackedVertex));
    m_indexBufferView = {};
    m_indexBufferView.BufferLocation = m_indexBuffer.GetGPUAddress();

    m_indexBufferView.SizeInBytes = static_cast<UINT>(indexCount * sizeof(unsigned int));
    m_indexBufferView.Format = DXGI_FORMAT_R32_UINT;
    return true;
}

bool Mesh::SetGPUGeneratedGeometryCounts(
    size_t vertexCount,
    size_t indexCount)
{
    if (!m_gpuWritable ||
        !m_vertexBuffer.GetResource() ||
        !m_indexBuffer.GetResource() ||
        vertexCount == 0)
    {
        return false;
    }

    if (indexCount == 0 ||
        vertexCount > m_vertexCapacity ||
        indexCount > m_indexCapacity ||
        indexCount % 3 != 0)
    {
        return false;
    }

    const size_t vertexBytes = vertexCount * m_layout.GetStride();
    const size_t indexBytes = indexCount * sizeof(unsigned int);

    m_vertexCount = vertexCount;
    m_indexCount = indexCount;
    ResetMetadata();

    m_vertexBufferView.SizeInBytes = static_cast<UINT>(vertexBytes);
    m_indexBufferView.SizeInBytes = static_cast<UINT>(indexBytes);

    return true;
}

bool Mesh::ReplaceGeometry(
    ID3D12Device* device,
    ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap,
    const void* vertices,
    size_t vertexCount,
    const unsigned int* indices,
    size_t indexCount)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    // The clusters and the displacement records describe the old geometry.
    m_clusterRanges.clear();
    ReleaseDisplacementRecords();
    m_displacementSource = {};
    m_displacementRecordsFailed = false;

    const size_t stride = m_layout.GetStride();

    if (m_gpuWritable ||
        !device ||
        !vertices ||
        !indices)
    {
        return false;
    }

    if (vertexCount == 0 ||
        indexCount == 0 ||
        !IsIndexed() ||
        stride == 0)
    {
        return false;
    }

    if (stride > UINT_MAX ||
        vertexCount > UINT_MAX / stride ||
        indexCount > UINT_MAX / sizeof(unsigned int) ||
        m_vertexBuffer.GetDescriptorIndex() == UINT_MAX)
    {
        return false;
    }

    if (m_indexBuffer.GetDescriptorIndex() == UINT_MAX)
    {
        return false;
    }

    // The new vertices are in the layout the mesh was created from.
    const bool packs = stride == sizeof(PackedVertex);
    const VertexLayout layout = packs ? CreateVertexLayout() : m_layout;
    const MeshBounds newBounds = CalculateBounds(vertices, vertexCount, layout);

    if (!newBounds.valid)
    {
        return false;
    }

    const size_t vertexBytes = vertexCount * stride;
    const size_t indexBytes = indexCount * sizeof(unsigned int);

    const D3D12_RESOURCE_STATES vertexState =
        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    const D3D12_RESOURCE_STATES indexState =
        D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    Buffer preparedVertices;
    Buffer preparedIndices;

    const std::vector<PackedVertex> packed = packs ? PackVertices(vertices, vertexCount) : std::vector<PackedVertex>{};

    if (!m_vertexBuffer.PrepareReplacement(device, uploader, packs ? packed.data() : vertices, vertexBytes, vertexState,
            preparedVertices))
    {
        return false;
    }

    if (!m_indexBuffer.PrepareReplacement(device, uploader, indices, indexBytes, indexState, preparedIndices))
    {
        preparedVertices.Shutdown();
        return false;
    }

    // Both allocations and uploads have succeeded.
    // The caller must have drained rendering GPU work
    // before this method is invoked.

    const bool vertexCommitted = m_vertexBuffer.CommitReplacement(device, preparedVertices);

    const bool indexCommitted = vertexCommitted && m_indexBuffer.CommitReplacement(device, preparedIndices);

    preparedVertices.Shutdown();

    preparedIndices.Shutdown();

    if (!vertexCommitted || !indexCommitted)
    {
        return false;
    }

    m_vertexCount = vertexCount;
    m_indexCount = indexCount;
    m_rayClusters.reset();
    ResetMetadata();
    m_bounds = newBounds;
    m_surfaceArea = CalculateSurfaceArea(vertices, vertexCount, layout, indices, indexCount);

    m_vertexBufferView.BufferLocation = m_vertexBuffer.GetGPUAddress();
    m_vertexBufferView.StrideInBytes = static_cast<UINT>(stride);
    m_vertexBufferView.SizeInBytes = static_cast<UINT>(vertexBytes);

    m_indexBufferView.BufferLocation = m_indexBuffer.GetGPUAddress();
    m_indexBufferView.SizeInBytes = static_cast<UINT>(indexBytes);

    m_indexBufferView.Format = DXGI_FORMAT_R32_UINT;

    // The old colours do not belong to the new vertices: white, in place for the same reason as the edges below.
    if (m_vertexColors.GetDescriptorIndex() != UINT_MAX)
    {
        const std::vector<std::uint32_t> white(vertexCount, 0xFFFFFFFFu);
        Buffer preparedColors;
        const bool colorsReplaced = m_vertexColors.PrepareReplacement(device, uploader, white.data(),
            white.size() * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, preparedColors) &&
            m_vertexColors.CommitReplacement(device, preparedColors);
        preparedColors.Shutdown();

        if (!colorsReplaced)
        {
            m_vertexColors.Shutdown();
        }
    }

    // The new geometry's silhouette edges in place of the old ones (the caller has drained GPU work, as above). Instance
    // records keep the descriptor they were built with, so an existing table is replaced in place and a new one waits
    // for the next record build. A table that cannot be prepared is cleared, which only drops the clipping.
    std::vector<std::uint32_t> silhouetteEdges = ::CalculateSilhouetteEdges(vertices, vertexCount, layout, indices,
        indexCount, m_bounds);

    if (m_silhouetteEdges.GetDescriptorIndex() != UINT_MAX)
    {
        if (silhouetteEdges.empty())
        {
            silhouetteEdges.assign(indexCount / 3, 0u);
        }

        Buffer preparedEdges;
        const bool edgesReplaced = m_silhouetteEdges.PrepareReplacement(device, uploader, silhouetteEdges.data(),
            silhouetteEdges.size() * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, preparedEdges) &&
            m_silhouetteEdges.CommitReplacement(device, preparedEdges);
        preparedEdges.Shutdown();

        if (!edgesReplaced)
        {
            m_silhouetteEdges.Shutdown();
        }
    }
    else if (!silhouetteEdges.empty() &&
        (!m_silhouetteEdges.Initialize(device, uploader, silhouetteEdges.data(),
            silhouetteEdges.size() * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) ||
         !m_silhouetteEdges.CreateRawSRV(device, descriptorHeap)))
    {
        m_silhouetteEdges.Shutdown();
    }

    return true;
}

std::uint64_t Mesh::GetGPUBytes() const
{
    const Buffer* buffers[] = {&m_vertexBuffer, &m_indexBuffer, &m_silhouetteEdges, &m_threadWidening, &m_levelMorph,
        &m_vertexColors, &m_triangleSlots, &m_clusters, &m_windStream, &m_windPrevious, &m_windClusterPositions,
        &m_rayRecordIndices, &m_displacementRecords};
    std::uint64_t bytes = 0;

    for(const Buffer* buffer : buffers)
    {
        bytes += buffer->GetResource() ? buffer->GetSize() : 0;
    }

    for(const auto& scaled : m_scaledDisplacementRecords)
    {
        bytes += scaled && scaled->buffer.GetResource() ? scaled->buffer.GetSize() : 0;
    }

    for(const Level& level : m_levels)
    {
        bytes += level.mesh ? level.mesh->GetGPUBytes() : 0;
    }

    return bytes;
}

void Mesh::Shutdown()
{
    m_vertexBuffer.Shutdown();
    m_indexBuffer.Shutdown();
    m_silhouetteEdges.Shutdown();
    m_threadWidening.Shutdown();
    m_vertexColors.Shutdown();
    m_triangleSlots.Shutdown();
    m_rayRecordIndices.Shutdown();

    m_levelMorph.Shutdown();
    m_clusters.Shutdown();
    m_windStream.Shutdown();
    m_windPrevious.Shutdown();
    m_windClusterPositions.Shutdown();
    m_windClusters.reset();
    m_windClusterKeep.reset();
    m_windClusterCorners = 0;
    m_windClustersReady = false;
    m_wind = {};
    m_windReach = 0.0f;
    m_windTrunk = {};
    m_threadWindSpans.clear();
    m_windSource = nullptr;
    m_clusterRanges.clear();
    m_rayClusters.reset();
    ReleaseDisplacementRecords();
    m_displacementSource = {};
    m_displacementRecordsFailed = false;

    for (Level& level : m_levels)
    {
        level.mesh->Shutdown();
    }

    m_levels.clear();
    m_vertexCount = 0;
    m_indexCount = 0;
    ResetMetadata();
    m_bounds = {};
    m_surfaceArea = 0.0;

    m_vertexCapacity = 0;
    m_indexCapacity = 0;
    m_vertexBufferView = {};
    m_indexBufferView = {};

    m_gpuWritable = false;
}

void Mesh::Bind(ID3D12GraphicsCommandList* commandList) const
{
    commandList->IASetVertexBuffers(0, 1, &m_vertexBufferView);

    if (IsIndexed())
    {
        commandList->IASetIndexBuffer(&m_indexBufferView);
    }
}

void Mesh::TransitionVertexBuffer(
    ID3D12GraphicsCommandList* commandList,
    D3D12_RESOURCE_STATES newState)
{
    m_vertexBuffer.Transition(commandList, newState);
}

ID3D12Resource* Mesh::GetIndexBufferResource() const
{
    return m_windSource ? m_windSource->GetIndexBufferResource() : m_indexBuffer.GetResource();
}

void Mesh::TransitionIndexBuffer(

    ID3D12GraphicsCommandList* commandList,
    D3D12_RESOURCE_STATES newState)
{
    // A wind pose's indices are its source's, which owns their state.
    if (!m_windSource)
    {
        m_indexBuffer.Transition(commandList, newState);
    }
}

size_t Mesh::GetVertexCount() const
{
    return m_vertexCount;
}

size_t Mesh::GetIndexCount() const
{
    return m_indexCount;
}

bool Mesh::IsIndexed() const
{
    return m_indexCount > 0;
}

D3D12_GPU_VIRTUAL_ADDRESS Mesh::GetVertexBufferAddress() const
{
    return m_vertexBuffer.GetGPUAddress();
}

D3D12_GPU_VIRTUAL_ADDRESS Mesh::GetIndexBufferAddress() const
{
    return m_windSource ? m_windSource->GetIndexBufferAddress() : m_indexBuffer.GetGPUAddress();
}

UINT Mesh::GetVertexStride() const
{
    return m_vertexBufferView.StrideInBytes;
}

DXGI_FORMAT Mesh::GetIndexFormat() const
{
    return m_indexBufferView.Format;
}

unsigned int Mesh::GetVertexBufferDescriptorIndex() const
{
    return m_vertexBuffer.GetDescriptorIndex();
}

unsigned int Mesh::GetIndexBufferDescriptorIndex() const
{
    return m_windSource ? m_windSource->GetIndexBufferDescriptorIndex() : m_indexBuffer.GetDescriptorIndex();
}

bool Mesh::InitializeThreadWidening(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
    const float* widening, size_t floatCount)
{
    m_threadWidening.Shutdown();

    if(!widening || floatCount != m_vertexCount * 4 || floatCount == 0)
    {
        return false;
    }

    if(!m_threadWidening.Initialize(device, uploader, widening, floatCount * sizeof(float),
           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true) ||
        !m_threadWidening.CreateRawSRV(device, descriptorHeap))
    {
        m_threadWidening.Shutdown();
        return false;
    }

    return true;
}

unsigned int Mesh::GetThreadWideningDescriptorIndex() const
{
    // A Thread Set cell's wind pose widens as its cell does (after the wind moved it).
    return m_windSource ? m_windSource->GetThreadWideningDescriptorIndex() : m_threadWidening.GetDescriptorIndex();
}

bool Mesh::InitializeLevelMorph(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
    const void* morph, size_t byteCount)
{
    m_levelMorph.Shutdown();

    if(!m_levelMorph.Initialize(device, uploader, morph, byteCount,
           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true) ||
        !m_levelMorph.CreateRawSRV(device, descriptorHeap))
    {
        m_levelMorph.Shutdown();
        return false;
    }

    return true;
}

unsigned int Mesh::GetLevelMorphDescriptorIndex() const
{
    return m_levelMorph.GetDescriptorIndex();
}

MeshBounds Mesh::GetRenderBounds() const
{
    MeshBounds bounds = m_bounds;
    // Foliage wind: what a pose of this mesh (or of a level, whose reach is the same) may reach.
    const Vector3 reach{m_windReach, m_windReach, m_windReach};

    if (m_windSource == nullptr && m_windReach > 0.0f && bounds.valid)
    {
        bounds.min = bounds.min - reach;
        bounds.max = bounds.max + reach;
    }

    for (const Level& level : m_levels)
    {
        const MeshBounds& other = level.mesh->m_bounds;
        bounds.min = {(std::min)(bounds.min.x, other.min.x - reach.x), (std::min)(bounds.min.y, other.min.y - reach.y),
            (std::min)(bounds.min.z, other.min.z - reach.z)};
        bounds.max = {(std::max)(bounds.max.x, other.max.x + reach.x), (std::max)(bounds.max.y, other.max.y + reach.y),
            (std::max)(bounds.max.z, other.max.z + reach.z)};
    }

    return bounds;
}

namespace
{
    // Mesh levels and displaced ray tracing meshes share one space of IDs (the level BLAS cache's keys).
    std::uint64_t NextLevelID()
    {
        static std::atomic<std::uint64_t> nextLevelID{1};
        return nextLevelID.fetch_add(1, std::memory_order_relaxed);
    }
}

void Mesh::AddLevel(std::unique_ptr<Mesh> level, float error)
{
    level->m_levelID = NextLevelID();
    m_levels.push_back({std::move(level), error});
}

bool Mesh::InitializeDisplacedRayTracing(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
    const DisplacedRayTracingSeed& seed)
{
    constexpr std::size_t VertexBytes = 32;
    const std::size_t baseTriangles = seed.slots.size();

    if (!device || m_vertexBuffer.GetResource() || m_indexBuffer.GetResource() || seed.baseVertexCount == 0 ||
        seed.vertexWords.size() != seed.baseVertexCount * (VertexBytes / 4) || seed.vertexCount < seed.baseVertexCount ||
        seed.recordIndices.size() != baseTriangles * 3 || seed.structureIndices.size() != baseTriangles * 3 ||
        seed.indexCount < baseTriangles * 3 || seed.indexCount % 3 != 0 || !seed.bounds.valid ||
        seed.vertexCount > UINT_MAX / VertexBytes || seed.indexCount > UINT_MAX / sizeof(std::uint32_t))
    {
        return false;
    }

    constexpr D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Buffer vertices;
    Buffer structureIndices;
    Buffer recordIndices;
    Buffer slots;
    const std::size_t triangles = seed.indexCount / 3;

    if (!vertices.InitializeGPUWritableSeeded(device, uploader, seed.vertexWords.data(), seed.vertexWords.size_bytes(),
            seed.vertexCount * VertexBytes, readState) ||
        !structureIndices.InitializeGPUWritableSeeded(device, uploader, seed.structureIndices.data(),
            seed.structureIndices.size_bytes(), seed.indexCount * sizeof(std::uint32_t), readState) ||
        !recordIndices.InitializeGPUWritableSeeded(device, uploader, seed.recordIndices.data(),
            seed.recordIndices.size_bytes(), seed.indexCount * sizeof(std::uint32_t), readState) ||
        !slots.InitializeGPUWritableSeeded(device, uploader, seed.slots.data(), seed.slots.size_bytes(),
            triangles * sizeof(std::uint32_t), readState) ||
        !vertices.CreateRawSRV(device, descriptorHeap) || !vertices.CreateRawUAV(device, descriptorHeap) ||
        !structureIndices.CreateRawSRV(device, descriptorHeap) || !structureIndices.CreateRawUAV(device, descriptorHeap) ||
        !recordIndices.CreateRawSRV(device, descriptorHeap) || !recordIndices.CreateRawUAV(device, descriptorHeap) ||
        !slots.CreateStructuredSRV(device, descriptorHeap, sizeof(std::uint32_t)) || !slots.CreateRawUAV(device, descriptorHeap))
    {
        vertices.Shutdown();
        structureIndices.Shutdown();
        recordIndices.Shutdown();
        slots.Shutdown();
        return false;
    }

    m_vertexBuffer = std::move(vertices);
    m_indexBuffer = std::move(structureIndices);
    m_rayRecordIndices = std::move(recordIndices);
    m_triangleSlots = std::move(slots);
    // A PackedVertex and the height g.
    m_layout = CreatePackedVertexLayout();
    m_layout.Add("DISPLACEMENTHEIGHT", 0, VertexAttributeType::Float, 28);
    m_bounds = seed.bounds;
    m_vertexCapacity = seed.vertexCount;
    m_indexCapacity = seed.indexCount;
    m_vertexCount = seed.vertexCount;
    m_indexCount = seed.indexCount;
    m_gpuWritable = true;
    ResetMetadata();
    m_vertexBufferView = {};
    m_vertexBufferView.BufferLocation = m_vertexBuffer.GetGPUAddress();
    m_vertexBufferView.StrideInBytes = static_cast<UINT>(VertexBytes);
    m_vertexBufferView.SizeInBytes = static_cast<UINT>(seed.vertexCount * VertexBytes);
    m_indexBufferView = {};
    m_indexBufferView.BufferLocation = m_indexBuffer.GetGPUAddress();
    m_indexBufferView.SizeInBytes = static_cast<UINT>(seed.indexCount * sizeof(std::uint32_t));
    m_indexBufferView.Format = DXGI_FORMAT_R32_UINT;
    m_levelID = NextLevelID();
    return true;
}

unsigned int Mesh::GetRayRecordIndexDescriptorIndex() const
{
    return m_rayRecordIndices.GetResource() ? m_rayRecordIndices.GetDescriptorIndex() : UINT_MAX;
}

Mesh::DisplacedRayTracingTargets Mesh::GetDisplacedRayTracingTargets() const
{
    DisplacedRayTracingTargets targets;

    if (IsDisplacedRayTracing())
    {
        targets.vertices = m_vertexBuffer.GetUAVDescriptorIndex();
        targets.recordIndices = m_rayRecordIndices.GetUAVDescriptorIndex();
        targets.structureIndices = m_indexBuffer.GetUAVDescriptorIndex();
        targets.slots = m_triangleSlots.GetUAVDescriptorIndex();
    }

    return targets;
}

void Mesh::BeginDisplacedRayTracingWrites(ID3D12GraphicsCommandList* commandList)
{
    for (Buffer* buffer : {&m_vertexBuffer, &m_indexBuffer, &m_rayRecordIndices, &m_triangleSlots})
    {
        buffer->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
}

void Mesh::EndDisplacedRayTracingWrites(ID3D12GraphicsCommandList* commandList)
{
    for (Buffer* buffer : {&m_vertexBuffer, &m_indexBuffer, &m_rayRecordIndices, &m_triangleSlots})
    {
        buffer->Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
}

bool Mesh::InitializeTriangleSlots(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
    const std::vector<std::uint32_t>& slots)
{
    m_triangleSlots.Shutdown();
    return !slots.empty() && m_triangleSlots.Initialize(device, uploader, slots.data(), slots.size() * sizeof(std::uint32_t),
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true) &&
        m_triangleSlots.CreateStructuredSRV(device, descriptorHeap, sizeof(std::uint32_t));
}

unsigned int Mesh::GetTriangleSlotDescriptorIndex() const
{
    return m_windSource ? m_windSource->GetTriangleSlotDescriptorIndex() : m_triangleSlots.GetDescriptorIndex();
}

bool Mesh::InitializeVertexColors(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
    const std::uint32_t* colors, size_t colorCount)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);
    m_vertexColors.Shutdown();

    if(!colors || colorCount != m_vertexCount || colorCount == 0)
    {
        return false;
    }

    if(!m_vertexColors.Initialize(device, uploader, colors, colorCount * sizeof(std::uint32_t),
           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, true) ||
        !m_vertexColors.CreateRawSRV(device, descriptorHeap))
    {
        m_vertexColors.Shutdown();
        return false;
    }

    return true;
}

unsigned int Mesh::GetVertexColorDescriptorIndex() const
{
    return m_windSource ? m_windSource->GetVertexColorDescriptorIndex() : m_vertexColors.GetDescriptorIndex();
}

void Mesh::SetWind(const MeshWindParameters& parameters, float reach)
{
    m_wind = parameters;
    m_windReach = parameters.profile == MeshWindProfile::None ? 0.0f : (std::max)(reach, 0.0f);
}

bool Mesh::InitializeWindStream(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
    const std::uint32_t* stream, size_t count)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);
    m_windStream.Shutdown();

    if(!stream || count != m_vertexCount || count == 0)
    {
        return false;
    }

    if(!m_windStream.Initialize(device, uploader, stream, count * sizeof(std::uint32_t),
           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true) ||
        !m_windStream.CreateRawSRV(device, descriptorHeap))
    {
        m_windStream.Shutdown();
        return false;
    }

    return true;
}

unsigned int Mesh::GetWindStreamDescriptorIndex() const
{
    return m_windStream.GetDescriptorIndex();
}

bool Mesh::InitializeWindPose(ID3D12Device* device, DescriptorHeap& descriptorHeap, const Mesh& source,
    const MeshWindParameters* adopted, float adoptedReach)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    if (!device || m_vertexBuffer.GetResource() || source.m_windSource || !source.IsIndexed() ||
        source.GetVertexStride() != sizeof(PackedVertex) || (source.GetWindStreamDescriptorIndex() == UINT_MAX && !adopted) ||
        source.m_vertexCount == 0 || source.m_vertexCount > UINT_MAX / sizeof(PackedVertex))
    {
        return false;
    }

    const bool morph = source.GetLevelMorphDescriptorIndex() != UINT_MAX;
    Buffer vertices;
    Buffer previous;
    Buffer levelMorph;

    if (!vertices.InitializeGPUWritable(device, source.m_vertexCount * sizeof(PackedVertex)) ||
        !previous.InitializeGPUWritable(device, source.m_vertexCount * 3 * sizeof(float)) ||
        (morph && !levelMorph.InitializeGPUWritable(device, source.m_vertexCount * 4 * sizeof(float))) ||
        !vertices.CreateRawSRV(device, descriptorHeap) || !vertices.CreateRawUAV(device, descriptorHeap) ||
        !previous.CreateRawSRV(device, descriptorHeap) || !previous.CreateRawUAV(device, descriptorHeap) ||
        (morph && (!levelMorph.CreateRawSRV(device, descriptorHeap) || !levelMorph.CreateRawUAV(device, descriptorHeap))))
    {
        vertices.Shutdown();
        previous.Shutdown();
        levelMorph.Shutdown();
        return false;
    }

    m_vertexBuffer = std::move(vertices);
    m_windPrevious = std::move(previous);
    m_levelMorph = std::move(levelMorph);
    m_windSource = &source;
    m_layout = source.m_layout;
    m_vertexCount = source.m_vertexCount;
    m_indexCount = source.m_indexCount;
    m_vertexCapacity = 0;
    m_indexCapacity = 0;
    m_gpuWritable = true;
    m_wind = adopted ? *adopted : source.m_wind;
    m_windReach = adopted ? (std::max)(adoptedReach, 0.0f) : source.m_windReach;
    m_windTrunk = source.m_windTrunk;
    m_surfaceArea = source.m_surfaceArea;
    m_bounds = source.m_bounds;
    m_bounds.min = m_bounds.min - Vector3{m_windReach, m_windReach, m_windReach};
    m_bounds.max = m_bounds.max + Vector3{m_windReach, m_windReach, m_windReach};
    m_metadata = source.GetMetadata();
    m_vertexBufferView = {};
    m_vertexBufferView.BufferLocation = m_vertexBuffer.GetGPUAddress();
    m_vertexBufferView.StrideInBytes = static_cast<UINT>(sizeof(PackedVertex));
    m_vertexBufferView.SizeInBytes = static_cast<UINT>(m_vertexCount * sizeof(PackedVertex));
    m_indexBufferView = source.m_indexBufferView;
    m_levelID = NextLevelID();
    return true;
}

unsigned int Mesh::GetWindPreviousDescriptorIndex() const
{
    return m_windSource ? m_windPrevious.GetDescriptorIndex() : UINT_MAX;
}

Mesh::WindPoseTargets Mesh::GetWindPoseTargets() const
{
    WindPoseTargets targets;

    if (m_windSource)
    {
        targets.vertices = m_vertexBuffer.GetUAVDescriptorIndex();
        targets.previous = m_windPrevious.GetUAVDescriptorIndex();
        targets.morph = m_levelMorph.GetResource() ? m_levelMorph.GetUAVDescriptorIndex() : UINT_MAX;
    }

    return targets;
}

void Mesh::BeginWindPoseWrites(ID3D12GraphicsCommandList* commandList)
{
    for (Buffer* buffer : {&m_vertexBuffer, &m_windPrevious, &m_levelMorph})
    {
        if (buffer->GetResource())
        {
            buffer->AssumeDecayedToCommon();
            buffer->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
    }
}

bool Mesh::InitializeWindClusters(ID3D12Device* device, DescriptorHeap& descriptorHeap,
    std::shared_ptr<const RayClusters> clusters, D3D12_GPU_VIRTUAL_ADDRESS corners, std::shared_ptr<const void> keep)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    if (!device || !m_windSource || !clusters || clusters->clusters.empty() || corners == 0 ||
        clusters->vertices.size() * 3 != clusters->positions.size() || clusters->corners.size() != m_indexCount)
    {
        return false;
    }

    Buffer positions;

    if (!positions.InitializeGPUWritable(device, clusters->positions.size() * sizeof(float)) ||
        !positions.CreateRawUAV(device, descriptorHeap))
    {
        positions.Shutdown();
        return false;
    }

    m_windClusterPositions = std::move(positions);
    m_windClusters = std::move(clusters);
    m_windClusterCorners = corners;
    m_windClusterKeep = std::move(keep);
    m_windClustersReady = false;
    return true;
}

Mesh::WindClusterInputs Mesh::GetWindClusterInputs() const
{
    if (!m_windClustersReady)
    {
        return {};
    }

    return {m_windClusters.get(), m_windClusterPositions.GetGPUAddress(), m_windClusterCorners};
}

void Mesh::BeginWindClusterWrites(ID3D12GraphicsCommandList* commandList)
{
    m_windClusterPositions.AssumeDecayedToCommon();
    m_windClusterPositions.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

void Mesh::EndWindClusterWrites(ID3D12GraphicsCommandList* commandList)
{
    // Cluster builds read their vertices as non-pixel shader resources.
    m_windClusterPositions.Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void Mesh::EndWindPoseWrites(ID3D12GraphicsCommandList* commandList)
{
    constexpr D3D12_RESOURCE_STATES readable = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    for (Buffer* buffer : {&m_vertexBuffer, &m_windPrevious, &m_levelMorph})
    {
        if (buffer->GetResource())
        {
            buffer->Transition(commandList, readable);
        }
    }
}

bool Mesh::InitializeClusters(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
    MeshClusters clusters)
{
    m_clusters.Shutdown();
    m_clusterRanges.clear();

    if(clusters.words.empty() || !m_clusters.Initialize(device, uploader, clusters.words.data(),
            clusters.words.size() * sizeof(std::uint32_t), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true) ||
        !m_clusters.CreateRawSRV(device, descriptorHeap))
    {
        m_clusters.Shutdown();
        return false;
    }

    m_clusterRanges = std::move(clusters.ranges);
    return true;
}

void Mesh::SetDisplacementSource(DisplacementSource source)
{
    ReleaseDisplacementRecords();
    const bool matches = source.adjacency && source.vertices && source.indices && source.vertexCount == m_vertexCount &&
        source.indexCount == m_indexCount && source.adjacency->Matches(source.vertexCount, source.indexCount);
    m_displacementSource = matches ? std::move(source) : DisplacementSource{};
}

void Mesh::ReleaseDisplacementRecords()
{
    m_displacementRecords.Shutdown();
    m_displacementRecordsFailed = false;

    for(const auto& scaled : m_scaledDisplacementRecords)
    {
        scaled->buffer.Shutdown();
    }

    m_scaledDisplacementRecords.clear();
}

unsigned int Mesh::EnsureDisplacementRecords(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
    const float* scale)
{
    if(!scale)
    {
        if(m_displacementRecords.GetDescriptorIndex() != UINT_MAX)
        {
            return m_displacementRecords.GetDescriptorIndex();
        }

        if(m_displacementRecordsFailed || !HasDisplacementSource())
        {
            return UINT_MAX;
        }

        const unsigned int index = BuildDisplacementRecords(device, uploader, descriptorHeap, m_displacementRecords, nullptr);
        m_displacementRecordsFailed = index == UINT_MAX;
        return index;
    }

    for(const auto& scaled : m_scaledDisplacementRecords)
    {
        if(scaled->scale[0] == scale[0] && scaled->scale[1] == scale[1] && scaled->scale[2] == scale[2])
        {
            return scaled->failed ? UINT_MAX : scaled->buffer.GetDescriptorIndex();
        }
    }

    if(!HasDisplacementSource() || m_scaledDisplacementRecords.size() >= MaximumScaledDisplacementRecords)
    {
        return UINT_MAX;
    }

    auto& scaled = *m_scaledDisplacementRecords.emplace_back(std::make_unique<ScaledDisplacementRecords>());
    std::copy(scale, scale + 3, scaled.scale);
    const unsigned int index = BuildDisplacementRecords(device, uploader, descriptorHeap, scaled.buffer, scale);
    scaled.failed = index == UINT_MAX;
    return index;
}

unsigned int Mesh::BuildDisplacementRecords(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
    Buffer& buffer, const float* scale)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);
    const std::vector<std::uint32_t> words = DisplacementMeshData::BuildTriangleRecords(
        {m_displacementSource.vertices, m_displacementSource.vertexCount},
        {m_displacementSource.indices, m_displacementSource.indexCount}, *m_displacementSource.adjacency,
        GetMetadata().submeshes, scale);

    if(words.empty() || !buffer.Initialize(device, uploader, words.data(), words.size() * sizeof(std::uint32_t),
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) ||
        !buffer.CreateRawSRV(device, descriptorHeap))
    {
        buffer.Shutdown();
        return UINT_MAX;
    }

    float extent = 0.0f;

    for(std::size_t triangle = 0; triangle < words.size() / DisplacementMeshData::TriangleWords; ++triangle)
    {
        float value = 0.0f;
        std::memcpy(&value, &words[triangle * DisplacementMeshData::TriangleWords + 3], sizeof(float));
        extent = (std::max)(extent, value);
    }

    m_displacementMaxUVExtent = extent;
    return buffer.GetDescriptorIndex();
}

unsigned int Mesh::GetClusterDescriptorIndex() const
{
    return m_clusters.GetDescriptorIndex();
}

const MeshClusters::Range* Mesh::FindClusters(std::uint32_t firstIndex) const
{
    const auto found = std::find_if(m_clusterRanges.begin(), m_clusterRanges.end(),
        [&](const MeshClusters::Range& range) { return range.firstIndex == firstIndex; });
    return found == m_clusterRanges.end() ? nullptr : &*found;
}

unsigned int Mesh::GetSilhouetteEdgeDescriptorIndex() const
{
    return m_windSource ? m_windSource->GetSilhouetteEdgeDescriptorIndex() : m_silhouetteEdges.GetDescriptorIndex();
}

const VertexLayout& Mesh::GetVertexLayout() const
{
    return m_layout;
}

const MeshBounds& Mesh::GetBounds() const
{
    return m_bounds;
}

unsigned int Mesh::GetVertexBufferUAVDescriptorIndex() const
{
    return m_vertexBuffer.GetUAVDescriptorIndex();
}

unsigned int Mesh::GetIndexBufferUAVDescriptorIndex() const
{
    return m_indexBuffer.GetUAVDescriptorIndex();
}

size_t Mesh::GetVertexCapacity() const
{
    return m_vertexCapacity;
}

size_t Mesh::GetIndexCapacity() const
{
    return m_indexCapacity;
}

ID3D12Resource* Mesh::GetVertexBufferResource() const
{
    return m_vertexBuffer.GetResource();
}

D3D12_RESOURCE_STATES Mesh::GetVertexBufferState() const
{
    return m_vertexBuffer.GetResourceState();
}

D3D12_RESOURCE_STATES Mesh::GetIndexBufferState() const
{
    return m_windSource ? m_windSource->GetIndexBufferState() : m_indexBuffer.GetResourceState();
}

std::uint64_t Mesh::NextMetadataStamp() noexcept
{
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

void Mesh::ResetMetadata() noexcept
{
    m_metadata.reset();
    m_metadataStamp = NextMetadataStamp();
    m_defaultMetadata.submeshes.front().indexCount = static_cast<uint32_t>(m_indexCount ? m_indexCount : m_vertexCount);
}

bool Mesh::SetMetadata(MeshMetadata metadata, std::string& error)
{
    if(!ValidateMeshMetadata(metadata, m_indexCount ? m_indexCount : m_vertexCount, error))
    {
        return false;
    }

    m_metadata = std::move(metadata);
    m_metadataStamp = NextMetadataStamp();
    return true;
}

const MeshMetadata& Mesh::GetMetadata() const noexcept
{
    return m_metadata ? *m_metadata : m_defaultMetadata;
}
