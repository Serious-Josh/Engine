#pragma once

#include "Math/Vector3.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Physics
{
// Cooked collision data of one mesh, in the mesh's own units: a triangle mesh with its search tree (Static bodies) or a convex
// hull (any body). Building it is slow, so it happens once (Cook*), off the main thread; its payload is stored and loaded back as
// is. Immutable; every body with the mesh shares it.
class CollisionGeometry
{
public:
    enum class Kind : std::uint32_t
    {
        Triangles = 0,
        Hull = 1
    };

    // Part of every stored payload and cache key. Raise it when the same mesh cooks to different data.
    static constexpr std::uint32_t CookRevision = 1;
    // Vertices closer than this (mesh units) become one, so that edges between flat neighbours are recognized.
    static constexpr float WeldDistance = 1.0e-4f;
    // A hull keeps at most this many vertices; Box3D indexes its half-edges with a byte.
    static constexpr int MaximumHullVertices = 40;

    // `normals` (per vertex, or empty) decides each triangle's solid side whatever its winding: the side they point to is outside.
    // Triangles without area are dropped. Null with `error` when nothing is left.
    static std::shared_ptr<const CollisionGeometry> CookTriangles(std::span<const Vector3> positions,
        std::span<const std::uint32_t> indices, std::span<const Vector3> normals, std::string& error);
    // Null with `error` for points that enclose no volume.
    static std::shared_ptr<const CollisionGeometry> CookHull(std::span<const Vector3> points, std::string& error);
    // Checks everything the simulation relies on (a damaged file never reaches it), then copies the payload.
    static std::shared_ptr<const CollisionGeometry> Load(std::span<const std::byte> payload, std::string& error);

    ~CollisionGeometry();
    CollisionGeometry(const CollisionGeometry&) = delete;
    CollisionGeometry& operator=(const CollisionGeometry&) = delete;

    Kind GetKind() const noexcept
    {
        return m_kind;
    }

    std::vector<std::byte> Payload() const;
    std::size_t GetByteCount() const noexcept
    {
        return m_bytes;
    }

    // Faces of the hull, or triangles.
    std::size_t GetFaceCount() const noexcept;
    std::size_t GetVertexCount() const noexcept;
    void GetBounds(Vector3& minimum, Vector3& maximum) const noexcept;
    // Line segments (pairs of points) of the hull's or the triangles' edges, each edge once, at most `maximumSegments`.
    std::vector<Vector3> EdgeLines(std::size_t maximumSegments) const;

private:
    friend class World;

    CollisionGeometry(Kind kind, std::span<const std::byte> native);

    struct Release
    {
        void operator()(std::byte* bytes) const noexcept;
    };

    // Box3D's b3MeshData or b3HullData.
    std::unique_ptr<std::byte[], Release> m_native;
    std::size_t m_bytes = 0;
    Kind m_kind = Kind::Triangles;
};
}
