#pragma once

#include "Math/Vector3.h"
#include "Renderer/Vertex.h"

#include <cmath>
#include <vector>

// The asset preview's shapes (sphere radius 1 framing): the Fast view's interactive renderer (MaterialPreviewInteractive.cpp) and
// the Full view's scene (AssetPreviewStage) build the same cube, plane, cylinder and ground from these.
namespace MaterialPreviewShapes
{
    inline Vertex MakeVertex(const Vector3& position, const Vector3& normal, float u, float v)
    {
        Vertex vertex{};
        vertex.position[0] = position.x;
        vertex.position[1] = position.y;
        vertex.position[2] = position.z;
        vertex.normal[0] = normal.x;
        vertex.normal[1] = normal.y;
        vertex.normal[2] = normal.z;
        vertex.uv[0] = u;
        vertex.uv[1] = v;
        return vertex;
    }

    struct ShapeGeometry
    {
        std::vector<Vertex> vertices;
        std::vector<unsigned int> indices;

        // Appends a quad (corners counterclockwise seen from its front) with the preview's winding: the sphere's
        // triangles have cross(b - a, c - a) pointing outward.
        void AddQuad(const Vector3 corners[4], const Vector3& normal, const float uvs[4][2])
        {
            const unsigned int first = static_cast<unsigned int>(vertices.size());

            for(unsigned int corner = 0; corner < 4; ++corner)
            {
                vertices.push_back(MakeVertex(corners[corner], normal, uvs[corner][0], uvs[corner][1]));
            }

            AddTriangle(first, first + 1, first + 2, normal);
            AddTriangle(first, first + 2, first + 3, normal);
        }

        void AddTriangle(unsigned int a, unsigned int b, unsigned int c, const Vector3& outward)
        {
            const auto position = [this](unsigned int index)
            {
                const auto& p = vertices[index].position;
                return Vector3{p[0], p[1], p[2]};
            };

            const Vector3 cross = Vector3::Cross(position(b) - position(a), position(c) - position(a));

            if(Vector3::Dot(cross, outward) >= 0.0f)
            {
                indices.insert(indices.end(), {a, b, c});
            }
            else
            {
                indices.insert(indices.end(), {a, c, b});
            }
        }
    };

    inline ShapeGeometry MakeCube()
    {
        ShapeGeometry cube;
        // Half extent 0.75: the cube's corners stay inside the sphere's framing.
        constexpr float h = 0.75f;
        const Vector3 normals[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        const float uvs[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};

        for(const Vector3& normal : normals)
        {
            // Two axes spanning the face.
            const Vector3 up = std::abs(normal.y) > 0.5f ? Vector3{0, 0, 1} : Vector3{0, 1, 0};
            const Vector3 side = Vector3::Cross(up, normal);
            const Vector3 center = normal * h;
            const Vector3 corners[4] = {center - side * h - up * h, center + side * h - up * h,
                center + side * h + up * h, center - side * h + up * h};
            cube.AddQuad(corners, normal, uvs);
        }

        return cube;
    }

    // A vertical two-sided square facing the default camera (both faces, so it reads from behind too).
    inline ShapeGeometry MakePlane()
    {
        ShapeGeometry plane;
        const float uvs[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
        const Vector3 front[4] = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
        plane.AddQuad(front, Vector3{0, 0, -1}, uvs);
        const Vector3 back[4] = {{1, -1, 0}, {-1, -1, 0}, {-1, 1, 0}, {1, 1, 0}};
        plane.AddQuad(back, Vector3{0, 0, 1}, uvs);
        return plane;
    }

    inline ShapeGeometry MakeCylinder()
    {
        ShapeGeometry cylinder;
        constexpr unsigned int segments = 48;
        constexpr float radius = 0.75f;
        constexpr float half = 0.9f;
        constexpr float pi = 3.14159265358979323846f;

        for(unsigned int segment = 0; segment <= segments; ++segment)
        {
            const float u = float(segment) / float(segments);
            const float angle = u * 2.0f * pi;
            const Vector3 normal{std::cos(angle), 0.0f, std::sin(angle)};
            cylinder.vertices.push_back(MakeVertex(Vector3{normal.x * radius, -half, normal.z * radius}, normal, u, 1.0f));
            cylinder.vertices.push_back(MakeVertex(Vector3{normal.x * radius, half, normal.z * radius}, normal, u, 0.0f));
        }

        for(unsigned int segment = 0; segment < segments; ++segment)
        {
            const unsigned int bottom = segment * 2;
            const float angle = (float(segment) + 0.5f) / float(segments) * 2.0f * pi;
            const Vector3 outward{std::cos(angle), 0.0f, std::sin(angle)};
            cylinder.AddTriangle(bottom, bottom + 2, bottom + 1, outward);
            cylinder.AddTriangle(bottom + 1, bottom + 2, bottom + 3, outward);
        }

        // Caps: a fan around a centre vertex each.
        for(const float y : {-half, half})
        {
            const Vector3 normal{0.0f, y > 0.0f ? 1.0f : -1.0f, 0.0f};
            const unsigned int centre = static_cast<unsigned int>(cylinder.vertices.size());
            cylinder.vertices.push_back(MakeVertex(Vector3{0.0f, y, 0.0f}, normal, 0.5f, 0.5f));

            for(unsigned int segment = 0; segment <= segments; ++segment)
            {
                const float angle = float(segment) / float(segments) * 2.0f * pi;
                const float x = std::cos(angle);
                const float z = std::sin(angle);
                cylinder.vertices.push_back(MakeVertex(Vector3{x * radius, y, z * radius}, normal, 0.5f + x * 0.5f,
                    0.5f - z * 0.5f));
            }

            for(unsigned int segment = 0; segment < segments; ++segment)
            {
                cylinder.AddTriangle(centre, centre + 1 + segment, centre + 2 + segment, normal);
            }
        }

        return cylinder;
    }

    // The ground: a 12 x 12 square at y = 0 facing up (the shader fades it out towards its edges).
    inline ShapeGeometry MakeGround()
    {
        ShapeGeometry ground;
        const float uvs[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
        const Vector3 corners[4] = {{-6, 0, -6}, {6, 0, -6}, {6, 0, 6}, {-6, 0, 6}};
        ground.AddQuad(corners, Vector3{0, 1, 0}, uvs);
        return ground;
    }
}
