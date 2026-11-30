#include "Renderer/Geometry/ThreadMeshGenerator.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>

namespace Threads
{
namespace
{
constexpr float TwoPi = 6.28318531f;
// Cuts closer than this (metres) to a ring or to another cut are dropped, so a cut never makes a sliver segment.
constexpr float MinimumCutSpacing = 1e-4f;

void SetVertex(Vertex& vertex, const Vector3& position, const Vector3& normal, float u, float v, const Vector3& tangent, float sign)
{
    vertex.position[0] = position.x;
    vertex.position[1] = position.y;
    vertex.position[2] = position.z;
    vertex.normal[0] = normal.x;
    vertex.normal[1] = normal.y;
    vertex.normal[2] = normal.z;
    vertex.uv[0] = u;
    vertex.uv[1] = v;
    vertex.tangent[0] = tangent.x;
    vertex.tangent[1] = tangent.y;
    vertex.tangent[2] = tangent.z;
    vertex.tangent[3] = sign;
}

void AppendCap(const Vector3& centre, const Frame& frame, bool start, float radius, std::uint32_t sides,
    std::vector<Vertex>& vertices, std::vector<std::uint32_t>& indices)
{
    const Vector3 facing = start ? frame.tangent * -1.0f : frame.tangent;
    const auto first = static_cast<std::uint32_t>(vertices.size());
    Vertex vertex{};
    // Planar UVs in metres across the cap.
    SetVertex(vertex, centre, facing, 0.0f, 0.0f, frame.normal, 1.0f);
    vertices.push_back(vertex);

    for(std::uint32_t j = 0; j < sides; ++j)
    {
        const float angle = TwoPi * static_cast<float>(j) / static_cast<float>(sides);
        const float c = std::cos(angle);
        const float s = std::sin(angle);
        SetVertex(vertex, centre + (frame.normal * c + frame.binormal * s) * radius, facing, c * radius, s * radius, frame.normal, 1.0f);
        vertices.push_back(vertex);
    }

    for(std::uint32_t j = 0; j < sides; ++j)
    {
        const std::uint32_t a = first + 1 + j;
        const std::uint32_t b = first + 1 + (j + 1) % sides;
        // Wound to face along `facing`, matching the tube's outward winding.
        indices.insert(indices.end(), start ? std::initializer_list<std::uint32_t>{first, b, a} : std::initializer_list<std::uint32_t>{first, a, b});
    }
}
// The widening record of each vertex AppendTube added from `firstVertex`: the side's rings first (their normals point
// straight out from the centre line), then each cap's centre and rim.
void AppendWidening(const std::vector<Vertex>& vertices, std::size_t firstVertex, const TubeStatistics& tube,
    const ThreadGeometryInput& input, std::vector<float>& widening)
{
    const std::size_t sideVertices = tube.sides == 0 ? 0 : static_cast<std::size_t>(tube.segments + 1) * (tube.sides + 1);
    const auto push = [&](float x, float y, float z) { widening.insert(widening.end(), {x, y, z, input.radius}); };

    for(std::size_t i = firstVertex; i < vertices.size() && i < firstVertex + sideVertices; ++i)
    {
        push(vertices[i].normal[0], vertices[i].normal[1], vertices[i].normal[2]);
    }

    for(std::size_t i = firstVertex + sideVertices; i < vertices.size();)
    {
        // A cap: its centre, then `sides` rim vertices `radius` out from it.
        const Vertex& centre = vertices[i];
        push(0.0f, 0.0f, 0.0f);
        ++i;

        for(std::uint32_t j = 0; j < tube.sides && i < vertices.size(); ++j, ++i)
        {
            const float inverse = 1.0f / input.radius;
            push((vertices[i].position[0] - centre.position[0]) * inverse, (vertices[i].position[1] - centre.position[1]) * inverse,
                (vertices[i].position[2] - centre.position[2]) * inverse);
        }
    }
}

// A thread's tube before it is written out: the centre line's rings (simplified, plus any cell cuts), their frames, U
// (metres from the thread's start) at each ring, and the side count. A piece of the tube is a range of these rings, so two
// pieces that meet at a cut write the same ring from the same values and join without a seam.
struct TubeRings
{
    std::vector<Vector3> points;
    std::vector<Frame> frames;
    std::vector<float> u;
    std::uint32_t sides = 0;
};

std::vector<Vector3> SimplifiedPath(const ThreadGeometryInput& input)
{
    const std::vector<std::uint32_t> keep = SimplifyByChordError(input.path, ChordTolerance(input.radius, input.detail));
    std::vector<Vector3> points;
    points.reserve(keep.size());

    for(std::uint32_t index : keep)
    {
        points.push_back(input.path[index]);
    }

    return points;
}

TubeRings MakeRings(std::vector<Vector3> points, const ThreadGeometryInput& input)
{
    TubeRings rings;
    rings.frames = RotationMinimizingFrames(points);
    rings.sides = CrossSectionSides(input.radius, input.detail);
    rings.u.resize(points.size(), 0.0f);

    for(std::size_t i = 1; i < points.size(); ++i)
    {
        rings.u[i] = rings.u[i - 1] + (points[i] - points[i - 1]).Length();
    }

    rings.points = std::move(points);
    return rings;
}

// Writes rings `first` to `last` (inclusive, at least two) as one tube, with caps when asked.
TubeStatistics AppendRings(const TubeRings& rings, std::size_t first, std::size_t last, const ThreadGeometryInput& input,
    bool capStart, bool capEnd, std::vector<Vertex>& vertices, std::vector<std::uint32_t>& indices)
{
    TubeStatistics statistics;
    const std::uint32_t sides = rings.sides;
    const auto count = static_cast<std::uint32_t>(last - first + 1);
    const auto firstVertex = static_cast<std::uint32_t>(vertices.size());
    const float circumference = input.wrapOnce ? 1.0f : TwoPi * input.radius;
    vertices.reserve(vertices.size() + static_cast<std::size_t>(count) * (sides + 1));

    for(std::size_t i = first; i <= last; ++i)
    {
        const Frame& frame = rings.frames[i];
        const float u = rings.u[i];
        const float twist = input.twistRate * u;

        // sides + 1 columns: the seam is duplicated so V runs 0 to the circumference without wrapping.
        for(std::uint32_t j = 0; j <= sides; ++j)
        {
            const float fraction = static_cast<float>(j) / static_cast<float>(sides);
            const float angle = TwoPi * fraction;
            const Vector3 normal = frame.normal * std::cos(angle) + frame.binormal * std::sin(angle);
            Vertex vertex{};
            // Tangent follows +U (along); the bitangent sign makes cross(N, T) * w point along +V (around).
            SetVertex(vertex, rings.points[i] + normal * input.radius, normal, u, fraction * circumference + twist, frame.tangent, -1.0f);
            vertices.push_back(vertex);
        }
    }

    const std::uint32_t columns = sides + 1;

    for(std::uint32_t i = 0; i + 1 < count; ++i)
    {
        for(std::uint32_t j = 0; j < sides; ++j)
        {
            const std::uint32_t a = firstVertex + i * columns + j;
            const std::uint32_t b = a + columns;
            // Outward-facing, the same winding as SphereGenerator: (here, around, along).
            indices.insert(indices.end(), {a, a + 1, b, b, a + 1, b + 1});
        }
    }

    statistics.segments = count - 1;
    statistics.sides = sides;
    statistics.triangles = 2 * statistics.segments * sides;

    if(capStart)
    {
        AppendCap(rings.points[first], rings.frames[first], true, input.radius, sides, vertices, indices);
        statistics.triangles += sides;
    }

    if(capEnd)
    {
        AppendCap(rings.points[last], rings.frames[last], false, input.radius, sides, vertices, indices);
        statistics.triangles += sides;
    }

    return statistics;
}

float Coordinate(const Vector3& point, int axis) noexcept
{
    return axis == 0 ? point.x : axis == 1 ? point.y : point.z;
}

// The centre line with a point added wherever a segment crosses a cell boundary (a plane where x, y or z is a multiple of
// `cellSize`), so every segment then lies in one cell.
std::vector<Vector3> CutAtCellBoundaries(const std::vector<Vector3>& points, float cellSize)
{
    std::vector<Vector3> cut;
    cut.reserve(points.size() + 8);
    std::vector<float> crossings;

    for(std::size_t i = 0; i + 1 < points.size(); ++i)
    {
        const Vector3& a = points[i];
        const Vector3& b = points[i + 1];
        const float length = (b - a).Length();
        cut.push_back(a);
        crossings.clear();

        for(int axis = 0; axis < 3 && length > 2.0f * MinimumCutSpacing; ++axis)
        {
            const float from = Coordinate(a, axis);
            const float to = Coordinate(b, axis);
            const auto cellA = static_cast<std::int64_t>(std::floor(from / cellSize));
            const auto cellB = static_cast<std::int64_t>(std::floor(to / cellSize));

            for(std::int64_t boundary = (std::min)(cellA, cellB) + 1; boundary <= (std::max)(cellA, cellB); ++boundary)
            {
                crossings.push_back((static_cast<float>(boundary) * cellSize - from) / (to - from));
            }
        }

        std::sort(crossings.begin(), crossings.end());
        const float minimum = MinimumCutSpacing / (std::max)(length, MinimumCutSpacing);
        float previous = 0.0f;

        for(float t : crossings)
        {
            if(t - previous >= minimum && 1.0f - t >= minimum)
            {
                cut.push_back(a + (b - a) * t);
                previous = t;
            }
        }
    }

    cut.push_back(points.back());
    return cut;
}

CellKey CellOfSegment(const Vector3& a, const Vector3& b, float cellSize) noexcept
{
    const Vector3 midpoint = (a + b) * 0.5f;
    return {static_cast<std::int32_t>(std::floor(midpoint.x / cellSize)), static_cast<std::int32_t>(std::floor(midpoint.y / cellSize)),
        static_cast<std::int32_t>(std::floor(midpoint.z / cellSize))};
}

// One piece of a thread's tube: rings `first` to `last` of the thread's rings, all in one cell.
struct TubePiece
{
    std::size_t thread = 0;
    std::size_t first = 0;
    std::size_t last = 0;
    bool capStart = false;
    bool capEnd = false;
};
} // namespace

TubeStatistics AppendTube(const ThreadGeometryInput& input, std::vector<Vertex>& vertices, std::vector<std::uint32_t>& indices)
{
    if(input.path.size() < 2 || input.radius <= 0.0f)
    {
        return {};
    }

    const TubeRings rings = MakeRings(SimplifiedPath(input), input);
    return AppendRings(rings, 0, rings.points.size() - 1, input, input.capStart, input.capEnd, vertices, indices);
}

CellKey CellOf(std::span<const Vector3> path, float cellSize) noexcept
{
    if(path.empty())
    {
        return {};
    }

    Vector3 midpoint = path.front();
    const float half = PolylineLength(path) * 0.5f;
    float walked = 0.0f;

    for(std::size_t i = 1; i < path.size(); ++i)
    {
        const float step = (path[i] - path[i - 1]).Length();

        if(walked + step >= half && step > 0.0f)
        {
            midpoint = path[i - 1] + (path[i] - path[i - 1]) * ((half - walked) / step);
            break;
        }

        walked += step;
        midpoint = path[i];
    }

    return {static_cast<std::int32_t>(std::floor(midpoint.x / cellSize)), static_cast<std::int32_t>(std::floor(midpoint.y / cellSize)),
        static_cast<std::int32_t>(std::floor(midpoint.z / cellSize))};
}

std::vector<CellMesh> BuildCells(std::span<const ThreadGeometryInput> threads, std::span<const std::string> materialNames, float cellSize)
{
    // Each thread's rings, cut at the cell boundaries, then split into runs of segments that share a cell.
    std::vector<TubeRings> rings(threads.size());
    // Cell -> material -> pieces (in thread order), both ordered, so output is deterministic.
    std::map<CellKey, std::map<std::uint32_t, std::vector<TubePiece>>> grouped;

    for(std::size_t t = 0; t < threads.size(); ++t)
    {
        const ThreadGeometryInput& thread = threads[t];

        if(thread.path.size() < 2 || thread.radius <= 0.0f)
        {
            continue;
        }

        std::vector<Vector3> points = SimplifiedPath(thread);

        if(cellSize > 0.0f)
        {
            points = CutAtCellBoundaries(points, cellSize);
        }

        rings[t] = MakeRings(std::move(points), thread);
        const std::vector<Vector3>& centre = rings[t].points;
        const auto cellOf = [&](std::size_t segment)
        { return cellSize > 0.0f ? CellOfSegment(centre[segment], centre[segment + 1], cellSize) : CellKey{}; };
        std::size_t first = 0;
        CellKey key = cellOf(0);

        for(std::size_t segment = 1; segment <= centre.size() - 1; ++segment)
        {
            const bool end = segment == centre.size() - 1;
            const CellKey next = end ? key : cellOf(segment);

            if(end || !(next == key))
            {
                // Caps only at the thread's real ends, never at a cut.
                grouped[key][thread.material].push_back({t, first, segment, first == 0 && thread.capStart, end && thread.capEnd});
                first = segment;
                key = next;
            }
        }
    }

    std::vector<CellMesh> cells;
    cells.reserve(grouped.size());

    for(const auto& [key, byMaterial] : grouped)
    {
        CellMesh cell;
        cell.key = key;
        constexpr float Infinity = std::numeric_limits<float>::infinity();
        cell.boundsMin = {Infinity, Infinity, Infinity};
        cell.boundsMax = {-Infinity, -Infinity, -Infinity};

        for(const auto& [material, pieces] : byMaterial)
        {
            const auto firstIndex = static_cast<std::uint32_t>(cell.indices.size());

            for(std::size_t p = 0; p < pieces.size(); ++p)
            {
                const TubePiece& piece = pieces[p];
                const ThreadGeometryInput& thread = threads[piece.thread];
                const std::size_t firstVertex = cell.vertices.size();
                const TubeStatistics tube = AppendRings(rings[piece.thread], piece.first, piece.last, thread, piece.capStart,
                    piece.capEnd, cell.vertices, cell.indices);
                // A thread that leaves the cell and comes back has two pieces here; it counts once. A thread has one
                // material, so its pieces in a cell are neighbours in this list.
                cell.threadCount += p == 0 || pieces[p - 1].thread != piece.thread ? 1 : 0;
                AppendWidening(cell.vertices, firstVertex, tube, thread, cell.widening);
            }

            const auto indexCount = static_cast<std::uint32_t>(cell.indices.size()) - firstIndex;

            if(indexCount == 0)
            {
                continue;
            }

            const auto slot = static_cast<std::uint32_t>(cell.materials.size());
            std::string name = material < materialNames.size() ? materialNames[material] : "Material " + std::to_string(material);

            if(name.empty())
            {
                name = "Default Material";
            }
            cell.materials.push_back(material);
            cell.metadata.materialSlots.push_back({"thread:" + std::to_string(material), name, UINT32_MAX});
            cell.metadata.submeshes.push_back({firstIndex, indexCount, slot, name});
        }

        if(cell.indices.empty())
        {
            continue;
        }

        for(const Vertex& vertex : cell.vertices)
        {
            cell.boundsMin = {(std::min)(cell.boundsMin.x, vertex.position[0]), (std::min)(cell.boundsMin.y, vertex.position[1]),
                (std::min)(cell.boundsMin.z, vertex.position[2])};
            cell.boundsMax = {(std::max)(cell.boundsMax.x, vertex.position[0]), (std::max)(cell.boundsMax.y, vertex.position[1]),
                (std::max)(cell.boundsMax.z, vertex.position[2])};
        }

        cells.push_back(std::move(cell));
    }

    return cells;
}
} // namespace Threads
