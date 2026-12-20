#include "Physics/CollisionGeometry.h"

#include <box3d/collision.h>
#include <box3d/types.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <new>
#include <type_traits>
#include <utility>

namespace Physics
{
namespace
{
constexpr std::size_t NativeAlignment = 64;
// Box3D walks the triangle tree with fixed stacks; the smallest holds this many nodes.
constexpr int MaximumTreeHeight = 64;

struct PayloadHeader
{
    std::uint64_t magic = 0x314C4F4347454E45ull; // "ENGCOL1" and a zero, as stored.
    std::uint32_t kind = 0;
    std::uint32_t revision = CollisionGeometry::CookRevision;
    std::uint64_t bytes = 0;
    std::uint64_t digest = 0;
};

static_assert(sizeof(PayloadHeader) == 32 && std::is_trivially_copyable_v<PayloadHeader>);

std::uint64_t Digest(std::span<const std::byte> bytes)
{
    std::uint64_t digest = 0xCBF29CE484222325ull;

    while(!bytes.empty())
    {
        const std::size_t count = (std::min)(bytes.size(), sizeof(std::uint64_t));
        std::uint64_t word = 0;
        std::memcpy(&word, bytes.data(), count);
        digest = (digest ^ word) * 0x9E3779B97F4A7C15ull;
        digest ^= digest >> 32;
        bytes = bytes.subspan(count);
    }

    return digest;
}

bool IsFinite(const b3Vec3& value)
{
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

b3Vec3 ToNative(const Vector3& value)
{
    return {value.x, value.y, value.z};
}

Vector3 FromNative(const b3Vec3& value)
{
    return {value.x, value.y, value.z};
}

// Whether `count` elements at `offset` lie inside the block, aligned.
template<typename Element>
bool HoldsArray(std::size_t bytes, std::size_t headerBytes, int offset, int count)
{
    if(offset < 0 || count < 0 || static_cast<std::size_t>(offset) < headerBytes || offset % alignof(Element) != 0)
    {
        return false;
    }

    return static_cast<std::size_t>(offset) <= bytes && static_cast<std::size_t>(count) <= (bytes - offset) / sizeof(Element);
}

template<typename Element>
const Element* ArrayAt(const void* native, int offset)
{
    return reinterpret_cast<const Element*>(static_cast<const std::byte*>(native) + offset);
}

// The tree, from the root: child links stay inside and point forward, leaves name existing triangles.
bool IsUsableTree(const b3MeshData& mesh, const b3MeshNode* nodes)
{
    struct Visit
    {
        int node;
        int depth;
    };

    std::vector<Visit> pending{{0, 1}};
    int visited = 0;

    while(!pending.empty())
    {
        const Visit visit = pending.back();
        pending.pop_back();
        const b3MeshNode& node = nodes[visit.node];

        if(++visited > mesh.nodeCount || visit.depth > MaximumTreeHeight || !IsFinite(node.lowerBound) || !IsFinite(node.upperBound))
        {
            return false;
        }

        if(node.data.asLeaf.type == 3)
        {
            const std::uint64_t end = std::uint64_t{node.triangleOffset} + node.data.asLeaf.triangleCount;

            if(end > static_cast<std::uint64_t>(mesh.triangleCount))
            {
                return false;
            }

            continue;
        }

        const std::uint64_t second = static_cast<std::uint64_t>(visit.node) + node.data.asNode.childOffset;

        if(node.data.asNode.childOffset < 2 || second >= static_cast<std::uint64_t>(mesh.nodeCount))
        {
            return false;
        }

        pending.push_back({static_cast<int>(second), visit.depth + 1});
        pending.push_back({visit.node + 1, visit.depth + 1});
    }

    return true;
}

bool IsUsableMesh(const void* native, std::size_t bytes)
{
    if(bytes < sizeof(b3MeshData))
    {
        return false;
    }

    const auto& mesh = *static_cast<const b3MeshData*>(native);
    constexpr std::size_t Header = sizeof(b3MeshData);
    const bool layout = mesh.version == B3_MESH_VERSION && static_cast<std::size_t>(mesh.byteCount) == bytes && mesh.hash != 0 &&
        mesh.nodeCount > 0 && mesh.vertexCount >= 3 && mesh.triangleCount > 0 && mesh.materialCount >= 1 &&
        HoldsArray<b3MeshNode>(bytes, Header, mesh.nodeOffset, mesh.nodeCount) &&
        HoldsArray<b3Vec3>(bytes, Header, mesh.vertexOffset, mesh.vertexCount) &&
        HoldsArray<b3MeshTriangle>(bytes, Header, mesh.triangleOffset, mesh.triangleCount) &&
        HoldsArray<std::uint8_t>(bytes, Header, mesh.materialOffset, mesh.triangleCount) &&
        HoldsArray<std::uint8_t>(bytes, Header, mesh.flagsOffset, mesh.triangleCount);

    if(!layout || !IsFinite(mesh.bounds.lowerBound) || !IsFinite(mesh.bounds.upperBound))
    {
        return false;
    }

    const auto* vertices = ArrayAt<b3Vec3>(native, mesh.vertexOffset);
    const auto* triangles = ArrayAt<b3MeshTriangle>(native, mesh.triangleOffset);
    const auto* materials = ArrayAt<std::uint8_t>(native, mesh.materialOffset);
    const auto known = [&mesh](int vertex)
    {
        return vertex >= 0 && vertex < mesh.vertexCount;
    };

    if(!std::all_of(vertices, vertices + mesh.vertexCount, IsFinite))
    {
        return false;
    }

    for(int index = 0; index < mesh.triangleCount; ++index)
    {
        const b3MeshTriangle& triangle = triangles[index];

        if(!known(triangle.index1) || !known(triangle.index2) || !known(triangle.index3) || materials[index] != 0)
        {
            return false;
        }
    }

    return IsUsableTree(mesh, ArrayAt<b3MeshNode>(native, mesh.nodeOffset));
}

bool IsUsableHull(const void* native, std::size_t bytes)
{
    if(bytes < sizeof(b3HullData))
    {
        return false;
    }

    const auto& hull = *static_cast<const b3HullData*>(native);
    constexpr std::size_t Header = sizeof(b3HullData);
    const bool layout = hull.version == B3_HULL_VERSION && static_cast<std::size_t>(hull.byteCount) == bytes && hull.hash != 0 &&
        hull.vertexCount >= 4 && hull.vertexCount <= 256 && hull.faceCount >= 4 && hull.faceCount <= 256 && hull.edgeCount >= 12 &&
        hull.edgeCount <= 256 && hull.vertexCount - hull.edgeCount / 2 + hull.faceCount == 2 &&
        HoldsArray<b3HullVertex>(bytes, Header, hull.vertexOffset, hull.vertexCount) &&
        HoldsArray<b3Vec3>(bytes, Header, hull.pointOffset, hull.vertexCount) &&
        HoldsArray<b3HullHalfEdge>(bytes, Header, hull.edgeOffset, hull.edgeCount) &&
        HoldsArray<b3HullFace>(bytes, Header, hull.faceOffset, hull.faceCount) &&
        HoldsArray<b3Plane>(bytes, Header, hull.planeOffset, hull.faceCount);

    if(!layout || !IsFinite(hull.center) || !std::isfinite(hull.volume) || hull.volume <= 0.0f)
    {
        return false;
    }

    const auto* vertices = ArrayAt<b3HullVertex>(native, hull.vertexOffset);
    const auto* points = ArrayAt<b3Vec3>(native, hull.pointOffset);
    const auto* edges = ArrayAt<b3HullHalfEdge>(native, hull.edgeOffset);
    const auto* faces = ArrayAt<b3HullFace>(native, hull.faceOffset);

    for(int index = 0; index < hull.vertexCount; ++index)
    {
        if(!IsFinite(points[index]) || vertices[index].edge >= hull.edgeCount || edges[vertices[index].edge].origin != index)
        {
            return false;
        }
    }

    for(int index = 0; index < hull.edgeCount; ++index)
    {
        const b3HullHalfEdge& edge = edges[index];

        if(edge.next >= hull.edgeCount || edge.twin != (index ^ 1) || edge.origin >= hull.vertexCount || edge.face >= hull.faceCount)
        {
            return false;
        }
    }

    // Box3D walks each face's edges until it is back at the first.
    for(int face = 0; face < hull.faceCount; ++face)
    {
        int edge = faces[face].edge;
        int steps = 0;

        do
        {
            if(edge >= hull.edgeCount || edges[edge].face != face || ++steps > hull.edgeCount)
            {
                return false;
            }

            edge = edges[edge].next;
        }
        while(edge != faces[face].edge);
    }

    return true;
}

bool IsUsable(CollisionGeometry::Kind kind, const void* native, std::size_t bytes)
{
    return kind == CollisionGeometry::Kind::Hull ? IsUsableHull(native, bytes) : IsUsableMesh(native, bytes);
}
}

void CollisionGeometry::Release::operator()(std::byte* bytes) const noexcept
{
    ::operator delete[](bytes, std::align_val_t{NativeAlignment});
}

CollisionGeometry::CollisionGeometry(Kind kind, std::span<const std::byte> native)
    : m_native(static_cast<std::byte*>(::operator new[](native.size(), std::align_val_t{NativeAlignment}))), m_bytes(native.size()),
      m_kind(kind)
{
    std::memcpy(m_native.get(), native.data(), native.size());
}

CollisionGeometry::~CollisionGeometry() = default;

std::shared_ptr<const CollisionGeometry> CollisionGeometry::CookTriangles(std::span<const Vector3> positions,
    std::span<const std::uint32_t> indices, std::span<const Vector3> normals, std::string& error)
{
    error.clear();

    if(positions.size() < 3 || indices.size() < 3 || indices.size() % 3 != 0 || positions.size() > 0x7FFFFFFF / sizeof(b3Vec3) ||
        indices.size() > 0x7FFFFFFF / sizeof(std::int32_t) || (!normals.empty() && normals.size() != positions.size()))
    {
        error = "The mesh has no usable triangles.";
        return nullptr;
    }

    std::vector<b3Vec3> vertices;
    vertices.reserve(positions.size());
    std::ranges::transform(positions, std::back_inserter(vertices), ToNative);

    if(!std::ranges::all_of(vertices, IsFinite))
    {
        error = "The mesh has a vertex position that is not a number.";
        return nullptr;
    }

    std::vector<std::int32_t> corners;
    corners.reserve(indices.size());

    for(std::size_t first = 0; first < indices.size(); first += 3)
    {
        const std::uint32_t a = indices[first];
        std::uint32_t b = indices[first + 1];
        std::uint32_t c = indices[first + 2];

        if(a >= positions.size() || b >= positions.size() || c >= positions.size())
        {
            error = "The mesh has a triangle index past its last vertex.";
            return nullptr;
        }

        if(!normals.empty())
        {
            const Vector3 winding = Vector3::Cross(positions[b] - positions[a], positions[c] - positions[a]);

            if(Vector3::Dot(winding, normals[a] + normals[b] + normals[c]) < 0.0f)
            {
                std::swap(b, c);
            }
        }

        corners.insert(corners.end(), {static_cast<std::int32_t>(a), static_cast<std::int32_t>(b), static_cast<std::int32_t>(c)});
    }

    b3MeshDef definition{};
    definition.vertices = vertices.data();
    definition.indices = corners.data();
    definition.vertexCount = static_cast<int>(vertices.size());
    definition.triangleCount = static_cast<int>(corners.size() / 3);
    definition.weldVertices = true;
    definition.weldTolerance = WeldDistance;
    definition.identifyEdges = true;
    b3MeshData* const mesh = b3CreateMesh(&definition, nullptr, 0);

    if(!mesh)
    {
        error = "The mesh has no triangle large enough to collide with.";
        return nullptr;
    }

    std::shared_ptr<const CollisionGeometry> cooked;

    if(IsUsableMesh(mesh, static_cast<std::size_t>(mesh->byteCount)))
    {
        cooked.reset(new CollisionGeometry(Kind::Triangles,
            {reinterpret_cast<const std::byte*>(mesh), static_cast<std::size_t>(mesh->byteCount)}));
    }
    else
    {
        error = "The mesh's collision search tree is too deep.";
    }

    b3DestroyMesh(mesh);
    return cooked;
}

std::shared_ptr<const CollisionGeometry> CollisionGeometry::CookHull(std::span<const Vector3> points, std::string& error)
{
    error.clear();
    std::vector<b3Vec3> native;
    native.reserve(points.size());
    std::ranges::transform(points, std::back_inserter(native), ToNative);

    if(points.size() > 0x7FFFFFFF / sizeof(b3Vec3) || !std::ranges::all_of(native, IsFinite))
    {
        error = "The mesh has no usable vertex positions.";
        return nullptr;
    }

    b3HullData* const hull = b3CreateHull(native.data(), static_cast<int>(native.size()), MaximumHullVertices);

    if(!hull)
    {
        error = "The mesh is flat or too small for a convex hull.";
        return nullptr;
    }

    std::shared_ptr<const CollisionGeometry> cooked;

    if(IsUsableHull(hull, static_cast<std::size_t>(hull->byteCount)))
    {
        cooked.reset(new CollisionGeometry(Kind::Hull,
            {reinterpret_cast<const std::byte*>(hull), static_cast<std::size_t>(hull->byteCount)}));
    }
    else
    {
        error = "The mesh's convex hull encloses no volume.";
    }

    b3DestroyHull(hull);
    return cooked;
}

std::shared_ptr<const CollisionGeometry> CollisionGeometry::Load(std::span<const std::byte> payload, std::string& error)
{
    error.clear();
    const PayloadHeader expected;
    PayloadHeader header;

    if(payload.size() <= sizeof(header))
    {
        error = "The collision data is cut short.";
        return nullptr;
    }

    std::memcpy(&header, payload.data(), sizeof(header));
    const auto native = payload.subspan(sizeof(header));

    if(header.magic != expected.magic || header.revision != expected.revision || header.kind > static_cast<std::uint32_t>(Kind::Hull))
    {
        error = "The collision data was made by another version.";
        return nullptr;
    }

    if(header.bytes != native.size() || header.digest != Digest(native))
    {
        error = "The collision data is damaged.";
        return nullptr;
    }

    const std::shared_ptr<const CollisionGeometry> loaded(new CollisionGeometry(static_cast<Kind>(header.kind), native));

    if(!IsUsable(loaded->m_kind, loaded->m_native.get(), loaded->m_bytes))
    {
        error = "The collision data is damaged.";
        return nullptr;
    }

    return loaded;
}

std::vector<std::byte> CollisionGeometry::Payload() const
{
    const std::span<const std::byte> native(m_native.get(), m_bytes);
    PayloadHeader header;
    header.kind = static_cast<std::uint32_t>(m_kind);
    header.bytes = native.size();
    header.digest = Digest(native);
    std::vector<std::byte> payload(sizeof(header) + native.size());
    std::memcpy(payload.data(), &header, sizeof(header));
    std::memcpy(payload.data() + sizeof(header), native.data(), native.size());
    return payload;
}

std::size_t CollisionGeometry::GetFaceCount() const noexcept
{
    return m_kind == Kind::Hull ? reinterpret_cast<const b3HullData*>(m_native.get())->faceCount :
        reinterpret_cast<const b3MeshData*>(m_native.get())->triangleCount;
}

std::size_t CollisionGeometry::GetVertexCount() const noexcept
{
    return m_kind == Kind::Hull ? reinterpret_cast<const b3HullData*>(m_native.get())->vertexCount :
        reinterpret_cast<const b3MeshData*>(m_native.get())->vertexCount;
}

void CollisionGeometry::GetBounds(Vector3& minimum, Vector3& maximum) const noexcept
{
    const b3AABB& bounds = m_kind == Kind::Hull ? reinterpret_cast<const b3HullData*>(m_native.get())->aabb :
        reinterpret_cast<const b3MeshData*>(m_native.get())->bounds;
    minimum = FromNative(bounds.lowerBound);
    maximum = FromNative(bounds.upperBound);
}

std::vector<Vector3> CollisionGeometry::EdgeLines(std::size_t maximumSegments) const
{
    std::vector<Vector3> lines;

    if(m_kind == Kind::Hull)
    {
        const auto& hull = *reinterpret_cast<const b3HullData*>(m_native.get());
        const auto* points = ArrayAt<b3Vec3>(&hull, hull.pointOffset);
        const auto* edges = ArrayAt<b3HullHalfEdge>(&hull, hull.edgeOffset);

        for(int edge = 0; edge < hull.edgeCount && lines.size() / 2 < maximumSegments; edge += 2)
        {
            lines.push_back(FromNative(points[edges[edge].origin]));
            lines.push_back(FromNative(points[edges[edge + 1].origin]));
        }

        return lines;
    }

    const auto& mesh = *reinterpret_cast<const b3MeshData*>(m_native.get());
    const auto* vertices = ArrayAt<b3Vec3>(&mesh, mesh.vertexOffset);
    const auto* triangles = ArrayAt<b3MeshTriangle>(&mesh, mesh.triangleOffset);
    std::vector<std::pair<int, int>> edges;
    edges.reserve(static_cast<std::size_t>(mesh.triangleCount) * 3);

    for(int index = 0; index < mesh.triangleCount; ++index)
    {
        const b3MeshTriangle& triangle = triangles[index];
        edges.push_back(std::minmax({triangle.index1, triangle.index2}));
        edges.push_back(std::minmax({triangle.index2, triangle.index3}));
        edges.push_back(std::minmax({triangle.index3, triangle.index1}));
    }

    std::ranges::sort(edges);
    const auto repeated = std::ranges::unique(edges);
    edges.erase(repeated.begin(), repeated.end());
    edges.resize((std::min)(edges.size(), maximumSegments));

    for(const auto& [first, second] : edges)
    {
        lines.push_back(FromNative(vertices[first]));
        lines.push_back(FromNative(vertices[second]));
    }

    return lines;
}
}
