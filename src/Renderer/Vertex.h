#pragma once

#include "Renderer/VertexLayout.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// A mesh's vertex on the CPU and in files. The GPU has it as a PackedVertex.
struct Vertex
{
    float position[3];
    float normal[3];
    float uv[2];
    float tangent[4] = {1.0f, 0.0f, 0.0f, 1.0f};
};

static_assert(sizeof(Vertex) == 48);

static_assert(offsetof(Vertex, position) == 0);
static_assert(offsetof(Vertex, normal) == 12);
static_assert(offsetof(Vertex, uv) == 24);
static_assert(offsetof(Vertex, tangent) == 32);

inline VertexLayout CreateVertexLayout()
{
    VertexLayout layout;

    layout.Add("POSITION", 0, VertexAttributeType::Float3, offsetof(Vertex, position));
    layout.Add("NORMAL", 0, VertexAttributeType::Float3, offsetof(Vertex, normal));
    layout.Add("TEXCOORD", 0, VertexAttributeType::Float2, offsetof(Vertex, uv));
    layout.Add("TANGENT", 0, VertexAttributeType::Float4, offsetof(Vertex, tangent));

    return layout;
}

// A vertex in a mesh's vertex buffer. Positions and UVs are exact; the directions are octahedral (VertexPacking.hlsli).
struct PackedVertex
{
    float position[3];
    std::uint32_t normal;
    float uv[2];
    std::uint32_t tangent;
};

static_assert(sizeof(PackedVertex) == 28);
static_assert(offsetof(PackedVertex, position) == 0);

inline VertexLayout CreatePackedVertexLayout()
{
    VertexLayout layout;

    layout.Add("POSITION", 0, VertexAttributeType::Float3, offsetof(PackedVertex, position));
    layout.Add("NORMAL", 0, VertexAttributeType::UInt, offsetof(PackedVertex, normal));
    layout.Add("TEXCOORD", 0, VertexAttributeType::Float2, offsetof(PackedVertex, uv));
    layout.Add("TANGENT", 0, VertexAttributeType::UInt, offsetof(PackedVertex, tangent));

    return layout;
}

std::vector<PackedVertex> PackVertices(std::span<const Vertex> vertices);
