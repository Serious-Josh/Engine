#pragma once

#include "assets/ImportedMesh.h"
#include "assets/MeshImportUnits.h"

#include <cstddef>

// Levels of detail of an imported mesh (ImportedMesh::coarserLevels). CPU only, safe from any thread, deterministic.
namespace MeshLevels
{
    // Measures authored levels against level 0 and stores their errors.
    void MeasureErrors(ImportedMesh& mesh);

    // Adds simplified levels after the mesh's last one, each with about half the triangles of the one before. Stops when a
    // level would save too little, deviate too much from level 0, or take the mesh's geometry past `geometryByteLimit`.
    // Foliage without authored levels has its leaves thinned out instead (MeshFoliageLevels.cpp). `mode` is not Off.
    void Generate(ImportedMesh& mesh, MeshLevelMode mode, std::size_t geometryByteLimit);
}
