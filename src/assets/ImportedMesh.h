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

    MeshMetadata metadata;

    Vector3 boundsMin{};
    Vector3 boundsMax{};

    // Mesh::CalculateSilhouetteEdges of this geometry, computed by the preparation job so the main-thread upload skips it
    // (mesh loading P2). Unset: the upload computes it.
    std::optional<std::vector<std::uint32_t>> silhouetteEdges;
};
