#pragma once

#include "Renderer/Vertex.h"
#include "Math/Vector3.h"
#include "assets/MeshMetadata.h"

#include <cstdint>
#include <optional>
#include <vector>

struct ImportedMesh
{
    std::vector<Vertex> vertices;

    std::vector<uint32_t> indices;

    // Vertex colours: one RGBA8 value per vertex (R in the low byte), as authored in sRGB-like display values, or empty for a
    // mesh without colours (every vertex reads as white).
    std::vector<std::uint32_t> vertexColors;

    MeshMetadata metadata;

    Vector3 boundsMin{};
    Vector3 boundsMax{};

    // Mesh::CalculateSilhouetteEdges of this geometry, computed by the preparation job so the main-thread upload skips it
    // (mesh loading P2). Unset: the upload computes it.
    std::optional<std::vector<std::uint32_t>> silhouetteEdges;
};
