#pragma once

// Threads: tube meshes from finished thread paths, merged into cells (one mesh, BLAS, TLAS instance and draw per material per
// cell; never one object per thread). CPU only. Design sections 5 and 8.
//
// UVs: U is metres along the thread and V metres around it (the circumference), so a tiling material keeps its real-world
// size on every length and every radius and never stretches; the material's own tiling means repeats per metre. Rigid corners
// carry U through the bend. `wrapOnce` keeps V at 0 to 1 for textures authored as one wrap (a label, a seam line).

#include "Renderer/Geometry/ThreadMath.h"
#include "Renderer/Vertex.h"
#include "assets/MeshMetadata.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Threads
{
// One finished thread: its final path (solved, waved and, if settled, the settled points) and how to dress it.
struct ThreadGeometryInput
{
    std::vector<Vector3> path;
    float radius = 0.01f;
    Detail detail;
    // Index into the cell's material list (the caller's style or override materials).
    std::uint32_t material = 0;
    // V offset per metre of U, in metres around: spirals a rope's normal map.
    float twistRate = 0.0f;
    bool wrapOnce = false;
    // Flat caps at the ends (free ends; anchored ends usually sit inside what they attach to).
    bool capStart = false;
    bool capEnd = false;
    // Foliage wind (Threads sway, W9): metres along `path` where something holds the thread (anchors, supports, ties), in
    // order. Each pair bounds a span; a free end makes one more span from the last hold to the tip (or from the tip to the
    // first hold). Empty: the thread never moves in the wind.
    std::vector<float> holds;
    // How much the thread moves: 0 still (rigid), 1 a loose cable. A taut span moves less by its own small sag.
    float windAmount = 0.0f;
};

// Foliage wind (Threads sway, W9): one span of one thread, whole (not cut at cells), so every cell piece of it moves alike
// and the cut rings stay joined. The renderer drives its modes from the wind along it (WindDeform.hlsl).
struct WindSpan
{
    Vector3 start;
    Vector3 end;
    // Unit, across the chord in the span's sag plane (down the sag; for a taut span, as down as the chord allows), and the
    // sag in metres.
    Vector3 hang;
    float sag = 0.0f;
    // 0 still .. 1 a loose span (WindAmount and the sag).
    float amount = 0.0f;
    // A per-span phase in radians (so neighbouring spans do not swing together).
    float phase = 0.0f;
    // A free end: the start (tip at s = 0) or the end (tip at s = 1) is not held.
    bool freeStart = false;
    bool freeEnd = false;
    // Bundle winding: in a bundle (spans that leave and reach the same places together), how far this strand's middle lies
    // from the bundle's centre line (across it); zero outside a bundle. The strands wind about that centre line.
    Vector3 bundleOffset{0.0f, 0.0f, 0.0f};
};

// The GPU record of a WindSpan (WindDeform.hlsl's ThreadSpan), 16 floats.
inline constexpr std::size_t WindSpanFloats = 16;
void PackWindSpan(const WindSpan& span, float* record) noexcept;

struct TubeStatistics
{
    std::uint32_t segments = 0;
    std::uint32_t sides = 0;
    std::uint32_t triangles = 0;
};

// Simplifies `input.path` by the Detail's chord tolerance, then appends the tube's vertices and indices (indices offset by the
// current vertex count).
TubeStatistics AppendTube(const ThreadGeometryInput& input, std::vector<Vertex>& vertices, std::vector<std::uint32_t>& indices);

// Default cell edge (T6).
constexpr float CellSize = 32.0f;

struct CellKey
{
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t z = 0;
    bool operator==(const CellKey&) const = default;
    bool operator<(const CellKey& other) const noexcept
    {
        return x != other.x ? x < other.x : y != other.y ? y < other.y : z < other.z;
    }
};

// The cell holding the midpoint of a path (by length). BuildCells no longer places whole threads by it; it cuts them.
CellKey CellOf(std::span<const Vector3> path, float cellSize = CellSize) noexcept;

struct CellMesh
{
    CellKey key;
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
    // One submesh per material used in the cell, contiguous and in material order; slot i is material `materials[i]`.
    MeshMetadata metadata;
    std::vector<std::uint32_t> materials;
    Vector3 boundsMin;
    Vector3 boundsMax;
    std::uint32_t threadCount = 0;
    // Minimum-width widening (design §6, T7), four floats per vertex: the object-space unit direction from the tube's centre
    // line to the vertex (zero at a cap's centre) and the tube's radius. The vertex shader pushes a vertex out along it so a
    // distant thread never draws thinner than about a pixel; ray tracing keeps the true radius.
    std::vector<float> widening;
    // Foliage wind: per vertex, the span it belongs to (index into `windSpans`, high 16 bits) and how far along that span
    // it is (s from 0 to 1 in the low 16 bits). Empty when no thread of the cell moves in the wind.
    std::vector<std::uint32_t> windStream;
    std::vector<WindSpan> windSpans;
};

// Cuts each thread's tube at the cell boundaries and builds one merged mesh per cell from the pieces that lie in it, so a
// cell's bounds stay within the cell plus the tube radius. Pieces share the cut ring (position, frame, normals and U, metres
// from the thread's start), so they join without a seam; caps go only on a thread's real ends. A non-positive `cellSize`
// puts every thread whole in cell {0, 0, 0}. Cells come out in key order, so a rebuild is deterministic. `threadCount`
// counts each thread with a piece in the cell once. `materialNames` (optional, indexed by material) names the slots; missing names become "Material <n>".
std::vector<CellMesh> BuildCells(std::span<const ThreadGeometryInput> threads, std::span<const std::string> materialNames = {},
    float cellSize = CellSize);
} // namespace Threads
