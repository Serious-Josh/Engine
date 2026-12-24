#pragma once

#include "Renderer/Mesh.h"
#include "assets/ImportedMesh.h"
#include "Math/Matrix4.h"
#include "Scene/Camera.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <limits>
#include <vector>

namespace ViewportPicking
{
    struct Ray
    {
        Vector3 origin;
        Vector3 direction;
        float maxDistance = 0.0f;
    };

    inline bool UnprojectPoint(
        const Matrix4& inverseViewProjection,
        float x,
        float y,
        float z,
        Vector3& result)
    {
        const float w = inverseViewProjection.m[3][0] * x + inverseViewProjection.m[3][1] * y +
                        inverseViewProjection.m[3][2] * z + inverseViewProjection.m[3][3];

        if (!std::isfinite(w) || std::abs(w) < 0.000001f)
        {
            return false;
        }

        const float inverseW = 1.0f / w;

        result = {(inverseViewProjection.m[0][0] * x + inverseViewProjection.m[0][1] * y +
                   inverseViewProjection.m[0][2] * z + inverseViewProjection.m[0][3]) *
                      inverseW,
                  (inverseViewProjection.m[1][0] * x + inverseViewProjection.m[1][1] * y +
                   inverseViewProjection.m[1][2] * z + inverseViewProjection.m[1][3]) *
                      inverseW,
                  (inverseViewProjection.m[2][0] * x + inverseViewProjection.m[2][1] * y +
                   inverseViewProjection.m[2][2] * z + inverseViewProjection.m[2][3]) *
                      inverseW};

        return std::isfinite(result.x) && std::isfinite(result.y) && std::isfinite(result.z);
    }

    inline bool BuildPickingRay(
        const Camera& camera,
        float mouseX,
        float mouseY,
        float viewportWidth,
        float viewportHeight,
        Ray& ray)
    {
        if (viewportWidth <= 0.0f || viewportHeight <= 0.0f || !std::isfinite(mouseX) || !std::isfinite(mouseY))
        {
            return false;
        }

        const auto forward = camera.GetTarget() - camera.GetPosition();
        const auto right = Vector3::Cross({0.0f, 1.0f, 0.0f}, forward.Normalized());
        if(!std::isfinite(forward.Length()) || forward.Length() <= 0.000001f || right.Length() <= 0.000001f)
            return false;

        const float x = 2.0f * mouseX / viewportWidth - 1.0f;
        const float y = 1.0f - 2.0f * mouseY / viewportHeight;

        const Matrix4 viewProjection = camera.GetProjectionMatrix() * camera.GetViewMatrix();
        const Matrix4 inverseViewProjection = viewProjection.Inverse();

        // Scene depth is reversed: the near plane is at 1 and the far plane at 0.
        Vector3 nearPoint;
        Vector3 farPoint;

        if (!UnprojectPoint(inverseViewProjection, x, y, 1.0f, nearPoint) ||
            !UnprojectPoint(inverseViewProjection, x, y, 0.0f, farPoint))
        {
            return false;
        }

        const Vector3 difference = farPoint - nearPoint;
        const float distance = difference.Length();

        if (!std::isfinite(distance) || distance <= 0.000001f)
        {
            return false;
        }

        ray.origin = nearPoint;
        ray.direction = difference * (1.0f / distance);
        ray.maxDistance = distance;

        return true;
    }

    inline bool Finite(const Vector3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    inline Vector3 Point(const Matrix4& matrix, const Vector3& point)
    {
        return {matrix.m[0][0] * point.x + matrix.m[0][1] * point.y + matrix.m[0][2] * point.z + matrix.m[0][3],
            matrix.m[1][0] * point.x + matrix.m[1][1] * point.y + matrix.m[1][2] * point.z + matrix.m[1][3],
            matrix.m[2][0] * point.x + matrix.m[2][1] * point.y + matrix.m[2][2] * point.z + matrix.m[2][3]};
    }

    inline bool IntersectBounds(const Ray& ray, const MeshBounds& bounds, double limit)
    {
        if(!bounds.valid || !Finite(bounds.min) || !Finite(bounds.max)) return false;
        double nearDistance = 0.0, farDistance = (std::min)(double(ray.maxDistance), limit);
        const double origins[] = {ray.origin.x, ray.origin.y, ray.origin.z};
        const double directions[] = {ray.direction.x, ray.direction.y, ray.direction.z};
        const double minimums[] = {bounds.min.x, bounds.min.y, bounds.min.z};
        const double maximums[] = {bounds.max.x, bounds.max.y, bounds.max.z};
        for(size_t axis = 0; axis < 3; ++axis)
        {
            if(minimums[axis] > maximums[axis]) return false;
            if(directions[axis] == 0.0)
            {
                if(origins[axis] < minimums[axis] || origins[axis] > maximums[axis]) return false;
                continue;
            }
            double first = (minimums[axis] - origins[axis]) / directions[axis];
            double last = (maximums[axis] - origins[axis]) / directions[axis];
            if(first > last) std::swap(first, last);
            nearDistance = (std::max)(nearDistance, first);
            farDistance = (std::min)(farDistance, last);
            if(nearDistance > farDistance) return false;
        }
        return farDistance >= 0.0;
    }

    struct DoubleVector
    {
        double x, y, z;
        explicit DoubleVector(const Vector3& value) : x(value.x), y(value.y), z(value.z) {}
        DoubleVector(double a, double b, double c) : x(a), y(b), z(c) {}
        DoubleVector operator-(const DoubleVector& value) const { return {x - value.x, y - value.y, z - value.z}; }
        DoubleVector Cross(const DoubleVector& value) const
        {
            return {y * value.z - z * value.y, z * value.x - x * value.z, x * value.y - y * value.x};
        }
        double Dot(const DoubleVector& value) const { return x * value.x + y * value.y + z * value.z; }
    };

    inline bool IntersectTriangle(const Ray& ray, const Vector3& a, const Vector3& b,
        const Vector3& c, double& nearest)
    {
        if(!Finite(a) || !Finite(b) || !Finite(c)) return false;
        const auto edge1 = DoubleVector(b) - DoubleVector(a);
        const auto edge2 = DoubleVector(c) - DoubleVector(a);
        const DoubleVector direction(ray.direction);
        const auto cross = direction.Cross(edge2);
        const double determinant = edge1.Dot(cross);
        const auto normal = edge1.Cross(edge2);
        const double area = std::sqrt(normal.Dot(normal));
        // Match the existing placement raycast: two-sided Moller-Trumbore.
        if(!std::isfinite(area) || area == 0.0 || !std::isfinite(determinant) ||
            std::abs(determinant) <= area * 1e-12) return false;
        const auto offset = DoubleVector(ray.origin) - DoubleVector(a);
        const double u = offset.Dot(cross) / determinant;
        if(!std::isfinite(u) || u < 0.0 || u > 1.0) return false;
        const auto offsetCross = offset.Cross(edge1);
        const double v = direction.Dot(offsetCross) / determinant;
        const double distance = edge2.Dot(offsetCross) / determinant;
        if(!std::isfinite(v) || v < 0.0 || u + v > 1.0 || !std::isfinite(distance) ||
            distance <= 0.0 || distance > nearest || distance > ray.maxDistance) return false;
        nearest = distance;
        return true;
    }

    // Brush fixes (2026-12-23): IntersectMesh's world-bounds test alone (the mesh's box through the model, against the ray up
    // to `nearest`).
    inline bool RayReachesBounds(const Ray& ray, const Matrix4& model, const MeshBounds& localBounds, double nearest)
    {
        if(!localBounds.valid || !Finite(localBounds.min) || !Finite(localBounds.max) || std::isnan(nearest)) return false;
        MeshBounds worldBounds;
        for(unsigned int corner = 0; corner < 8; ++corner)
        {
            const auto world = Point(model, {corner & 1 ? localBounds.max.x : localBounds.min.x,
                corner & 2 ? localBounds.max.y : localBounds.min.y,
                corner & 4 ? localBounds.max.z : localBounds.min.z});
            if(!Finite(world)) return false;
            if(!worldBounds.valid) { worldBounds = {world, world, true}; continue; }
            worldBounds.min = {(std::min)(worldBounds.min.x, world.x), (std::min)(worldBounds.min.y, world.y), (std::min)(worldBounds.min.z, world.z)};
            worldBounds.max = {(std::max)(worldBounds.max.x, world.x), (std::max)(worldBounds.max.y, world.y), (std::max)(worldBounds.max.z, world.z)};
        }
        return IntersectBounds(ray, worldBounds, nearest);
    }

    inline bool IntersectMesh(const Ray& ray, const Matrix4& model, const MeshBounds& localBounds,
        const ImportedMesh& geometry, bool indexed, std::span<const MeshSubmesh> ranges, double& nearest,
        Vector3* hitNormal = nullptr)
    {
        if(!Finite(ray.origin) || !Finite(ray.direction) || !std::isfinite(ray.maxDistance) ||
            ray.maxDistance <= 0.0f || !localBounds.valid || geometry.vertices.empty() ||
            !Finite(localBounds.min) || !Finite(localBounds.max) || localBounds.min.x > localBounds.max.x ||
            localBounds.min.y > localBounds.max.y || localBounds.min.z > localBounds.max.z || std::isnan(nearest)) return false;
        for(const auto& row : model.m)
            for(const float value : row)
                if(!std::isfinite(value)) return false;
        MeshBounds worldBounds;
        for(unsigned int corner = 0; corner < 8; ++corner)
        {
            const auto world = Point(model, {corner & 1 ? localBounds.max.x : localBounds.min.x,
                corner & 2 ? localBounds.max.y : localBounds.min.y,
                corner & 4 ? localBounds.max.z : localBounds.min.z});
            if(!Finite(world)) return false;
            if(!worldBounds.valid) { worldBounds = {world, world, true}; continue; }
            worldBounds.min = {(std::min)(worldBounds.min.x, world.x), (std::min)(worldBounds.min.y, world.y), (std::min)(worldBounds.min.z, world.z)};
            worldBounds.max = {(std::max)(worldBounds.max.x, world.x), (std::max)(worldBounds.max.y, world.y), (std::max)(worldBounds.max.z, world.z)};
        }
        if(!IntersectBounds(ray, worldBounds, nearest)) return false;

        bool hit = false;
        const auto triangle = [&](size_t first)
        {
            const size_t a = indexed ? geometry.indices[first] : first;
            const size_t b = indexed ? geometry.indices[first + 1] : first + 1;
            const size_t c = indexed ? geometry.indices[first + 2] : first + 2;
            if(a >= geometry.vertices.size() || b >= geometry.vertices.size() || c >= geometry.vertices.size()) return;
            const auto position = [&](size_t index)
            {
                const auto& value = geometry.vertices[index].position;
                return Point(model, {value[0], value[1], value[2]});
            };
            // World-space triangles preserve the original ray parameter under
            // nonuniform/mirrored scales and avoid singular inverse transforms.
            const Vector3 pointA = position(a);
            const Vector3 pointB = position(b);
            const Vector3 pointC = position(c);

            if(IntersectTriangle(ray, pointA, pointB, pointC, nearest))
            {
                hit = true;

                // Decal phase P0: the nearest hit's world face normal (the placement tool's orientation).
                if(hitNormal)
                {
                    *hitNormal = Vector3::Cross(pointB - pointA, pointC - pointA).Normalized();
                }
            }
        };
        if(!indexed)
        {
            for(size_t first = 0; first + 2 < geometry.vertices.size(); first += 3) triangle(first);
        }
        else
        {
            for(const auto& range : ranges)
            {
                if(range.firstIndex > geometry.indices.size() || range.indexCount > geometry.indices.size() - range.firstIndex ||
                    range.firstIndex % 3 != 0 || range.indexCount % 3 != 0) continue;
                const size_t end = size_t(range.firstIndex) + range.indexCount;
                for(size_t first = range.firstIndex; first < end; first += 3) triangle(first);
            }
        }
        return hit;
    }

    // Brush fixes (2026-12-23): a bounding-volume tree over one mesh's triangles, so a surface raycast (the paint brush every
    // frame, decal placement) visits a few dozen triangles instead of all of them. Boxes are in the mesh's own space; the
    // triangles it finds are tested by IntersectTriangle in world space exactly as IntersectMesh tests them, so a hit's
    // distance and normal are the same (only which of two exactly tied triangles wins can differ).
    struct PickingTree
    {
        struct Node
        {
            float minimum[3];
            float maximum[3];
            // A leaf's first triangle in `triangles` and its count; an inner node's right child (the left one follows it).
            std::uint32_t first = 0;
            std::uint32_t count = 0;
        };

        std::vector<Node> nodes;
        // Each triangle's first index (into indices, or into vertices without them).
        std::vector<std::uint32_t> triangles;
    };

    namespace PickingTreeDetail
    {
        inline constexpr std::uint32_t LeafTriangles = 8u;

        struct Build
        {
            const ImportedMesh& geometry;
            bool indexed;
            std::vector<float> centroids;
            PickingTree& tree;

            Vector3 Position(std::uint32_t first, int corner) const
            {
                const std::size_t index = indexed ? geometry.indices[first + corner] : std::size_t(first) + corner;
                const auto& value = geometry.vertices[index].position;
                return {value[0], value[1], value[2]};
            }

            void Grow(PickingTree::Node& node, const Vector3& point) const
            {
                const float values[3] = {point.x, point.y, point.z};
                for(int axis = 0; axis < 3; ++axis)
                {
                    node.minimum[axis] = (std::min)(node.minimum[axis], values[axis]);
                    node.maximum[axis] = (std::max)(node.maximum[axis], values[axis]);
                }
            }

            // Builds the node for triangles [begin, end) at `at`; children are appended.
            void Split(std::size_t at, std::uint32_t begin, std::uint32_t end)
            {
                PickingTree::Node node;
                float centreMinimum[3];
                float centreMaximum[3];
                for(int axis = 0; axis < 3; ++axis)
                {
                    node.minimum[axis] = centreMinimum[axis] = (std::numeric_limits<float>::max)();
                    node.maximum[axis] = centreMaximum[axis] = -(std::numeric_limits<float>::max)();
                }
                for(std::uint32_t slot = begin; slot < end; ++slot)
                {
                    const std::uint32_t first = tree.triangles[slot];
                    for(int corner = 0; corner < 3; ++corner) Grow(node, Position(first, corner));
                    for(int axis = 0; axis < 3; ++axis)
                    {
                        const float centre = centroids[std::size_t(slot) * 3 + axis];
                        centreMinimum[axis] = (std::min)(centreMinimum[axis], centre);
                        centreMaximum[axis] = (std::max)(centreMaximum[axis], centre);
                    }
                }

                // Boxes grow by a hair so float rounding of the local ray never misses a triangle on a face.
                for(int axis = 0; axis < 3; ++axis)
                {
                    const float pad = (node.maximum[axis] - node.minimum[axis]) * 1.0e-4f + 1.0e-5f +
                        (std::max)(std::abs(node.minimum[axis]), std::abs(node.maximum[axis])) * 1.0e-6f;
                    node.minimum[axis] -= pad;
                    node.maximum[axis] += pad;
                }

                int axis = 0;
                for(int candidate = 1; candidate < 3; ++candidate)
                    if(centreMaximum[candidate] - centreMinimum[candidate] > centreMaximum[axis] - centreMinimum[axis]) axis = candidate;

                if(end - begin <= LeafTriangles || centreMaximum[axis] <= centreMinimum[axis])
                {
                    node.first = begin;
                    node.count = end - begin;
                    tree.nodes[at] = node;
                    return;
                }

                // Median split on the longest centroid axis (triangles and their centroids move together).
                const std::uint32_t middle = begin + (end - begin) / 2u;
                std::vector<std::uint32_t> order(end - begin);
                for(std::uint32_t slot = 0; slot < order.size(); ++slot) order[slot] = begin + slot;
                std::nth_element(order.begin(), order.begin() + (middle - begin), order.end(),
                    [this, axis](std::uint32_t left, std::uint32_t right)
                    {
                        return centroids[std::size_t(left) * 3 + axis] < centroids[std::size_t(right) * 3 + axis];
                    });
                std::vector<std::uint32_t> triangles(order.size());
                std::vector<float> centres(order.size() * 3);
                for(std::size_t slot = 0; slot < order.size(); ++slot)
                {
                    triangles[slot] = tree.triangles[order[slot]];
                    for(int component = 0; component < 3; ++component)
                        centres[slot * 3 + component] = centroids[std::size_t(order[slot]) * 3 + component];
                }
                std::copy(triangles.begin(), triangles.end(), tree.triangles.begin() + begin);
                std::copy(centres.begin(), centres.end(), centroids.begin() + std::size_t(begin) * 3);

                const std::size_t left = tree.nodes.size();
                tree.nodes.emplace_back();
                Split(left, begin, middle);
                const std::size_t right = tree.nodes.size();
                tree.nodes.emplace_back();
                Split(right, middle, end);
                node.first = static_cast<std::uint32_t>(right);
                node.count = 0;
                tree.nodes[at] = node;
            }
        };
    }

    // The tree over the triangles IntersectMesh would test (the same submesh range checks; triangles with an index past the
    // vertices are left out, as IntersectMesh skips them).
    inline PickingTree BuildPickingTree(const ImportedMesh& geometry, bool indexed, std::span<const MeshSubmesh> ranges)
    {
        PickingTree tree;
        const auto valid = [&](std::size_t first)
        {
            if(!indexed) return true;
            return geometry.indices[first] < geometry.vertices.size() && geometry.indices[first + 1] < geometry.vertices.size() &&
                geometry.indices[first + 2] < geometry.vertices.size();
        };
        if(!indexed)
        {
            for(std::size_t first = 0; first + 2 < geometry.vertices.size(); first += 3)
                tree.triangles.push_back(static_cast<std::uint32_t>(first));
        }
        else
        {
            for(const auto& range : ranges)
            {
                if(range.firstIndex > geometry.indices.size() || range.indexCount > geometry.indices.size() - range.firstIndex ||
                    range.firstIndex % 3 != 0 || range.indexCount % 3 != 0) continue;
                const std::size_t end = std::size_t(range.firstIndex) + range.indexCount;
                for(std::size_t first = range.firstIndex; first < end; first += 3)
                    if(valid(first)) tree.triangles.push_back(static_cast<std::uint32_t>(first));
            }
        }
        if(tree.triangles.empty()) return tree;

        PickingTreeDetail::Build build{geometry, indexed, std::vector<float>(tree.triangles.size() * 3), tree};
        for(std::size_t slot = 0; slot < tree.triangles.size(); ++slot)
        {
            Vector3 centre{0.0f, 0.0f, 0.0f};
            for(int corner = 0; corner < 3; ++corner) centre = centre + build.Position(tree.triangles[slot], corner);
            build.centroids[slot * 3 + 0] = centre.x / 3.0f;
            build.centroids[slot * 3 + 1] = centre.y / 3.0f;
            build.centroids[slot * 3 + 2] = centre.z / 3.0f;
        }
        tree.nodes.reserve(tree.triangles.size() / PickingTreeDetail::LeafTriangles * 2 + 1);
        tree.nodes.emplace_back();
        build.Split(0, 0, static_cast<std::uint32_t>(tree.triangles.size()));
        return tree;
    }

    // IntersectMesh through a PickingTree built from the same geometry. False (no hit) where IntersectMesh would be false;
    // falls back to IntersectMesh when the model cannot be inverted.
    inline bool IntersectMeshTree(const Ray& ray, const Matrix4& model, const MeshBounds& localBounds,
        const ImportedMesh& geometry, bool indexed, std::span<const MeshSubmesh> ranges, const PickingTree& tree, double& nearest,
        Vector3* hitNormal = nullptr)
    {
        if(tree.nodes.empty()) return false;
        if(!Finite(ray.origin) || !Finite(ray.direction) || !std::isfinite(ray.maxDistance) || ray.maxDistance <= 0.0f ||
            !localBounds.valid || geometry.vertices.empty() || std::isnan(nearest)) return false;
        for(const auto& row : model.m)
            for(const float value : row)
                if(!std::isfinite(value)) return false;

        const Matrix4 inverse = model.Inverse();
        bool invertible = true;
        for(const auto& row : inverse.m)
            for(const float value : row)
                if(!std::isfinite(value)) invertible = false;
        if(!invertible)
            return IntersectMesh(ray, model, localBounds, geometry, indexed, ranges, nearest, hitNormal);

        // The ray in the mesh's space keeps its parameter: origin through the full inverse, direction through its linear part.
        const Vector3 localOrigin = Point(inverse, ray.origin);
        const Vector3 localDirection{
            inverse.m[0][0] * ray.direction.x + inverse.m[0][1] * ray.direction.y + inverse.m[0][2] * ray.direction.z,
            inverse.m[1][0] * ray.direction.x + inverse.m[1][1] * ray.direction.y + inverse.m[1][2] * ray.direction.z,
            inverse.m[2][0] * ray.direction.x + inverse.m[2][1] * ray.direction.y + inverse.m[2][2] * ray.direction.z};
        if(!Finite(localOrigin) || !Finite(localDirection))
            return IntersectMesh(ray, model, localBounds, geometry, indexed, ranges, nearest, hitNormal);

        const double origin[3] = {localOrigin.x, localOrigin.y, localOrigin.z};
        const double direction[3] = {localDirection.x, localDirection.y, localDirection.z};
        // Box entry distance, or a negative value on a miss (limit: the nearest hit so far).
        const auto enter = [&](const PickingTree::Node& node, double limit)
        {
            double nearDistance = 0.0;
            double farDistance = (std::min)(double(ray.maxDistance), limit);
            for(int axis = 0; axis < 3; ++axis)
            {
                if(direction[axis] == 0.0)
                {
                    if(origin[axis] < node.minimum[axis] || origin[axis] > node.maximum[axis]) return -1.0;
                    continue;
                }
                double first = (node.minimum[axis] - origin[axis]) / direction[axis];
                double last = (node.maximum[axis] - origin[axis]) / direction[axis];
                if(first > last) std::swap(first, last);
                nearDistance = (std::max)(nearDistance, first);
                farDistance = (std::min)(farDistance, last);
                if(nearDistance > farDistance) return -1.0;
            }
            return farDistance >= 0.0 ? nearDistance : -1.0;
        };

        bool hit = false;
        std::uint32_t stack[128];
        int depth = 0;
        if(enter(tree.nodes[0], nearest) < 0.0) return false;
        stack[depth++] = 0u;
        while(depth > 0)
        {
            const PickingTree::Node& node = tree.nodes[stack[--depth]];
            if(enter(node, nearest) < 0.0) continue;
            if(node.count > 0u)
            {
                for(std::uint32_t slot = node.first; slot < node.first + node.count; ++slot)
                {
                    const std::uint32_t first = tree.triangles[slot];
                    const auto position = [&](int corner)
                    {
                        const std::size_t index = indexed ? geometry.indices[first + corner] : std::size_t(first) + corner;
                        const auto& value = geometry.vertices[index].position;
                        return Point(model, {value[0], value[1], value[2]});
                    };
                    const Vector3 pointA = position(0);
                    const Vector3 pointB = position(1);
                    const Vector3 pointC = position(2);
                    if(IntersectTriangle(ray, pointA, pointB, pointC, nearest))
                    {
                        hit = true;
                        if(hitNormal) *hitNormal = Vector3::Cross(pointB - pointA, pointC - pointA).Normalized();
                    }
                }
                continue;
            }
            // Nearer child last, so it is visited first.
            const std::uint32_t left = static_cast<std::uint32_t>(&node - tree.nodes.data()) + 1u;
            const std::uint32_t right = node.first;
            const double leftEntry = enter(tree.nodes[left], nearest);
            const double rightEntry = enter(tree.nodes[right], nearest);
            if(depth + 2 > 128) return IntersectMesh(ray, model, localBounds, geometry, indexed, ranges, nearest, hitNormal) || hit;
            if(leftEntry >= 0.0 && rightEntry >= 0.0)
            {
                stack[depth++] = leftEntry <= rightEntry ? right : left;
                stack[depth++] = leftEntry <= rightEntry ? left : right;
            }
            else if(leftEntry >= 0.0) stack[depth++] = left;
            else if(rightEntry >= 0.0) stack[depth++] = right;
        }
        return hit;
    }

    // No candidate array or per-click allocation. The callback borrows current scene geometry.
    template<class IntersectCandidate>
    size_t PickNearest(size_t count, double limit, IntersectCandidate intersect)
    {
        size_t selected = (std::numeric_limits<size_t>::max)();
        double nearest = limit;
        for(size_t index = 0; index < count; ++index)
        {
            double distance = nearest;
            if(intersect(index, distance) && std::isfinite(distance) && distance > 0.0 && distance <= nearest &&
                (selected == (std::numeric_limits<size_t>::max)() || distance < nearest))
            {
                nearest = distance;
                selected = index;
            }
        }
        return selected;
    }
}
