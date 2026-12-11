#include "Renderer/MeshDisplacementAdjacency.h"

#include "Renderer/Vertex.h"

#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace
{
    using Vector = std::array<double, 3>;

    double Dot(const Vector& a, const Vector& b)
    {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    }

    double Length(const Vector& a)
    {
        return std::sqrt(Dot(a, a));
    }

    // Normals closer than this (about 0.8 degrees) count as one plane.
    constexpr double kSameNormalCosine = 0.9999;

    // Jacobi rotations: diagonalises the symmetric `matrix` in place (its diagonal the eigenvalues) and leaves the
    // eigenvectors in the columns of `eigenvectors` (which start as the identity).
    void SymmetricEigen(double matrix[3][3], double eigenvectors[3][3])
    {
        for(int sweep = 0; sweep < 32; ++sweep)
        {
            const double offDiagonal = std::abs(matrix[0][1]) + std::abs(matrix[0][2]) + std::abs(matrix[1][2]);

            if(offDiagonal < 1.0e-15)
            {
                break;
            }

            for(int p = 0; p < 2; ++p)
            {
                for(int q = p + 1; q < 3; ++q)
                {
                    if(std::abs(matrix[p][q]) < 1.0e-18)
                    {
                        continue;
                    }

                    const double theta = (matrix[q][q] - matrix[p][p]) / (2.0 * matrix[p][q]);
                    const double t = (theta >= 0.0 ? 1.0 : -1.0) / (std::abs(theta) + std::sqrt(theta * theta + 1.0));
                    const double c = 1.0 / std::sqrt(t * t + 1.0);
                    const double s = t * c;

                    for(int k = 0; k < 3; ++k)
                    {
                        const double kp = matrix[k][p];
                        const double kq = matrix[k][q];
                        matrix[k][p] = c * kp - s * kq;
                        matrix[k][q] = s * kp + c * kq;
                    }

                    for(int k = 0; k < 3; ++k)
                    {
                        const double pk = matrix[p][k];
                        const double qk = matrix[q][k];
                        matrix[p][k] = c * pk - s * qk;
                        matrix[q][k] = s * pk + c * qk;
                    }

                    for(int k = 0; k < 3; ++k)
                    {
                        const double kp = eigenvectors[k][p];
                        const double kq = eigenvectors[k][q];
                        eigenvectors[k][p] = c * kp - s * kq;
                        eigenvectors[k][q] = s * kp + c * kq;
                    }
                }
            }
        }
    }

    // Least squares for d . n_i = 1 over the distinct normals: (sum n n^T) d = sum n, solved through the symmetric 3x3
    // eigen decomposition (Jacobi) so that rank-deficient systems (two planes, a ring of nearly equal normals) take the
    // minimum-norm solution instead of blowing up.
    Vector SolveMiter(const std::vector<Vector>& normals)
    {
        if(normals.size() == 1)
        {
            return normals.front();
        }

        if(normals.size() == 2)
        {
            // d = a (n1 + n2) with a = 1 / (1 + n1 . n2): exact for two planes.
            const double cosine = Dot(normals[0], normals[1]);
            const double scale = 1.0 / (std::max)(1.0 + cosine, 1.0e-6);
            return {(normals[0][0] + normals[1][0]) * scale, (normals[0][1] + normals[1][1]) * scale,
                (normals[0][2] + normals[1][2]) * scale};
        }

        double matrix[3][3] = {};
        Vector rightSide{};

        for(const Vector& normal : normals)
        {
            for(int row = 0; row < 3; ++row)
            {
                for(int column = 0; column < 3; ++column)
                {
                    matrix[row][column] += normal[row] * normal[column];
                }

                rightSide[row] += normal[row];
            }
        }

        double eigenvectors[3][3] = {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}};
        SymmetricEigen(matrix, eigenvectors);

        const double largest = (std::max)({matrix[0][0], matrix[1][1], matrix[2][2]});
        Vector direction{};

        for(int axis = 0; axis < 3; ++axis)
        {
            const double eigenvalue = matrix[axis][axis];

            // Directions the normals barely constrain keep no component (minimum norm).
            if(!(eigenvalue > 1.0e-3 * largest))
            {
                continue;
            }

            const Vector eigenvector{eigenvectors[0][axis], eigenvectors[1][axis], eigenvectors[2][axis]};
            const double coefficient = Dot(eigenvector, rightSide) / eigenvalue;

            for(int k = 0; k < 3; ++k)
            {
                direction[k] += coefficient * eigenvector[k];
            }
        }

        return direction;
    }

    bool SameUV(const Vertex& a, const Vertex& b)
    {
        return a.uv[0] == b.uv[0] && a.uv[1] == b.uv[1];
    }
}

MeshDisplacementAdjacency BuildMeshDisplacementAdjacency(std::span<const Vertex> vertices,
    std::span<const std::uint32_t> indices)
{
    MeshDisplacementAdjacency adjacency;
    const std::size_t vertexCount = vertices.size();
    const std::size_t triangleCount = indices.size() / 3;

    if(vertexCount == 0 || triangleCount == 0)
    {
        return adjacency;
    }

    // Weld groups by exact position (meshoptimizer maps every vertex to the first one with the same position).
    adjacency.weldedVertex.resize(vertexCount);
    meshopt_generatePositionRemap(adjacency.weldedVertex.data(), vertices[0].position, vertexCount, sizeof(Vertex));

    // The distinct authored normals of each group.
    std::vector<std::vector<Vector>> groupNormals(vertexCount);

    for(std::size_t vertex = 0; vertex < vertexCount; ++vertex)
    {
        const Vertex& source = vertices[vertex];
        Vector normal{source.normal[0], source.normal[1], source.normal[2]};
        const double length = Length(normal);

        if(!(length > 1.0e-12) || !std::isfinite(length))
        {
            continue;
        }

        for(double& component : normal)
        {
            component /= length;
        }

        std::vector<Vector>& normals = groupNormals[adjacency.weldedVertex[vertex]];
        const bool known = std::any_of(normals.begin(), normals.end(), [&](const Vector& existing)
        {
            return Dot(existing, normal) > kSameNormalCosine;
        });

        if(!known)
        {
            normals.push_back(normal);
        }
    }

    // Half-edges keyed by their welded endpoints (lower first), sorted so that the pairing is deterministic.
    struct HalfEdgeKey
    {
        std::uint32_t low;
        std::uint32_t high;
        std::uint32_t halfEdge;
    };

    std::vector<HalfEdgeKey> keys;
    keys.reserve(triangleCount * 3);
    adjacency.oppositeHalfEdge.assign(triangleCount * 3, MeshDisplacementAdjacency::NoOpposite);

    for(std::size_t triangle = 0; triangle < triangleCount; ++triangle)
    {
        for(std::uint32_t edge = 0; edge < 3; ++edge)
        {
            const std::uint32_t from = adjacency.weldedVertex[indices[triangle * 3 + edge]];
            const std::uint32_t to = adjacency.weldedVertex[indices[triangle * 3 + (edge + 1) % 3]];

            // A degenerate edge (both ends welded together) joins nothing and is not a boundary.
            if(from == to)
            {
                continue;
            }

            keys.push_back({(std::min)(from, to), (std::max)(from, to), static_cast<std::uint32_t>(triangle * 3 + edge)});
        }
    }

    std::sort(keys.begin(), keys.end(), [](const HalfEdgeKey& a, const HalfEdgeKey& b)
    {
        if(a.low != b.low)
        {
            return a.low < b.low;
        }

        if(a.high != b.high)
        {
            return a.high < b.high;
        }

        return a.halfEdge < b.halfEdge;
    });

    std::vector<std::uint32_t> groupFlags(vertexCount, 0u);

    const auto flagEdge = [&](std::uint32_t halfEdge, std::uint32_t flag)
    {
        const std::size_t triangle = halfEdge / 3;
        const std::uint32_t edge = halfEdge % 3;
        groupFlags[adjacency.weldedVertex[indices[triangle * 3 + edge]]] |= flag;
        groupFlags[adjacency.weldedVertex[indices[triangle * 3 + (edge + 1) % 3]]] |= flag;
    };

    for(std::size_t first = 0; first < keys.size();)
    {
        std::size_t last = first + 1;

        while(last < keys.size() && keys[last].low == keys[first].low && keys[last].high == keys[first].high)
        {
            ++last;
        }

        // Exactly two sides make an interior edge; one side is a boundary, three or more a non-manifold edge, which is
        // treated as a boundary on every side (displacement fades to the base surface there, so it stays closed).
        if(last - first == 2)
        {
            const std::uint32_t a = keys[first].halfEdge;
            const std::uint32_t b = keys[first + 1].halfEdge;
            adjacency.oppositeHalfEdge[a] = b;
            adjacency.oppositeHalfEdge[b] = a;

            // A seam: the two sides disagree on the UV of either welded endpoint.
            const auto uvAt = [&](std::uint32_t halfEdge, std::uint32_t welded) -> const Vertex&
            {
                const std::size_t triangle = halfEdge / 3;
                const std::uint32_t edge = halfEdge % 3;
                const std::uint32_t from = indices[triangle * 3 + edge];
                const std::uint32_t to = indices[triangle * 3 + (edge + 1) % 3];
                return adjacency.weldedVertex[from] == welded ? vertices[from] : vertices[to];
            };

            const std::uint32_t low = keys[first].low;
            const std::uint32_t high = keys[first].high;

            if(!SameUV(uvAt(a, low), uvAt(b, low)) || !SameUV(uvAt(a, high), uvAt(b, high)))
            {
                flagEdge(a, MeshDisplacementAdjacency::VertexOnSeamEdge);
            }
        }
        else
        {
            for(std::size_t key = first; key < last; ++key)
            {
                flagEdge(keys[key].halfEdge, MeshDisplacementAdjacency::VertexOnOpenEdge);
            }
        }

        first = last;
    }

    // Per vertex: its group's direction and flags.
    std::vector<Vector> groupDirections(vertexCount, Vector{0.0, 0.0, 0.0});

    for(std::size_t group = 0; group < vertexCount; ++group)
    {
        if(adjacency.weldedVertex[group] != group || groupNormals[group].empty())
        {
            continue;
        }

        Vector direction = SolveMiter(groupNormals[group]);
        const double length = Length(direction);

        if(!std::isfinite(length) || !(length > 1.0e-6))
        {
            direction = groupNormals[group].front();
        }
        else if(length > MeshDisplacementAdjacency::MaximumDirectionLength)
        {
            for(double& component : direction)
            {
                component *= MeshDisplacementAdjacency::MaximumDirectionLength / length;
            }
        }

        groupDirections[group] = direction;
    }

    adjacency.directions.resize(vertexCount * 4);

    for(std::size_t vertex = 0; vertex < vertexCount; ++vertex)
    {
        const std::uint32_t group = adjacency.weldedVertex[vertex];
        const Vector& direction = groupDirections[group];
        float* destination = &adjacency.directions[vertex * 4];
        destination[0] = static_cast<float>(direction[0]);
        destination[1] = static_cast<float>(direction[1]);
        destination[2] = static_cast<float>(direction[2]);
        std::memcpy(&destination[3], &groupFlags[group], sizeof(std::uint32_t));
    }

    return adjacency;
}

std::vector<float> ScaledMeshDisplacementDirections(std::span<const Vertex> vertices,
    const MeshDisplacementAdjacency& adjacency, const float scale[3])
{
    const std::size_t vertexCount = vertices.size();

    if(adjacency.weldedVertex.size() != vertexCount || adjacency.directions.size() != vertexCount * 4)
    {
        return {};
    }

    const Vector inverse{1.0 / static_cast<double>(scale[0]), 1.0 / static_cast<double>(scale[1]),
        1.0 / static_cast<double>(scale[2])};

    // The distinct scaled-space normals of each group (as BuildMeshDisplacementAdjacency, after the normal transform).
    std::vector<std::vector<Vector>> groupNormals(vertexCount);

    for(std::size_t vertex = 0; vertex < vertexCount; ++vertex)
    {
        const Vertex& source = vertices[vertex];
        Vector normal{source.normal[0] * inverse[0], source.normal[1] * inverse[1], source.normal[2] * inverse[2]};
        const double length = Length(normal);

        if(!(length > 1.0e-12) || !std::isfinite(length))
        {
            continue;
        }

        for(double& component : normal)
        {
            component /= length;
        }

        std::vector<Vector>& normals = groupNormals[adjacency.weldedVertex[vertex]];
        const bool known = std::any_of(normals.begin(), normals.end(), [&](const Vector& existing)
        {
            return Dot(existing, normal) > kSameNormalCosine;
        });

        if(!known)
        {
            normals.push_back(normal);
        }
    }

    std::vector<Vector> groupDirections(vertexCount, Vector{0.0, 0.0, 0.0});

    for(std::size_t group = 0; group < vertexCount; ++group)
    {
        if(adjacency.weldedVertex[group] != group || groupNormals[group].empty())
        {
            continue;
        }

        Vector direction = SolveMiter(groupNormals[group]);
        const double length = Length(direction);

        if(!std::isfinite(length) || !(length > 1.0e-6))
        {
            direction = groupNormals[group].front();
        }
        else if(length > MeshDisplacementAdjacency::MaximumDirectionLength)
        {
            for(double& component : direction)
            {
                component *= MeshDisplacementAdjacency::MaximumDirectionLength / length;
            }
        }

        // Back to object space: the instance's scale stretches it into the scaled-space miter.
        groupDirections[group] = {direction[0] * inverse[0], direction[1] * inverse[1], direction[2] * inverse[2]};
    }

    std::vector<float> directions(vertexCount * 4);

    for(std::size_t vertex = 0; vertex < vertexCount; ++vertex)
    {
        const Vector& direction = groupDirections[adjacency.weldedVertex[vertex]];
        float* destination = &directions[vertex * 4];
        destination[0] = static_cast<float>(direction[0]);
        destination[1] = static_cast<float>(direction[1]);
        destination[2] = static_cast<float>(direction[2]);
        destination[3] = adjacency.directions[vertex * 4 + 3];
    }

    return directions;
}

MeshDisplacementSectors BuildMeshDisplacementSectors(std::span<const Vertex> vertices,
    const MeshDisplacementAdjacency& adjacency, const float* scale)
{
    MeshDisplacementSectors sectors;
    const std::size_t vertexCount = vertices.size();

    if(adjacency.weldedVertex.size() != vertexCount || adjacency.directions.size() != vertexCount * 4)
    {
        return sectors;
    }

    // The group miters the sectors split (bitwise kept for a group of one sector).
    std::vector<float> scaledDirections;

    if(scale)
    {
        scaledDirections = ScaledMeshDisplacementDirections(vertices, adjacency, scale);

        if(scaledDirections.empty())
        {
            return sectors;
        }
    }

    const std::vector<float>& miters = scale ? scaledDirections : adjacency.directions;
    const Vector inverse = scale ? Vector{1.0 / static_cast<double>(scale[0]), 1.0 / static_cast<double>(scale[1]),
        1.0 / static_cast<double>(scale[2])} : Vector{1.0, 1.0, 1.0};

    // The distinct normals of each group (as the miter's, in scaled space), and each vertex's among them (-1: none).
    std::vector<std::vector<Vector>> groupNormals(vertexCount);
    std::vector<int> vertexNormal(vertexCount, -1);

    for(std::size_t vertex = 0; vertex < vertexCount; ++vertex)
    {
        const Vertex& source = vertices[vertex];
        Vector normal{source.normal[0] * inverse[0], source.normal[1] * inverse[1], source.normal[2] * inverse[2]};
        const double length = Length(normal);

        if(!(length > 1.0e-12) || !std::isfinite(length))
        {
            continue;
        }

        for(double& component : normal)
        {
            component /= length;
        }

        std::vector<Vector>& normals = groupNormals[adjacency.weldedVertex[vertex]];
        const auto known = std::find_if(normals.begin(), normals.end(), [&](const Vector& existing)
        {
            return Dot(existing, normal) > kSameNormalCosine;
        });
        vertexNormal[vertex] = static_cast<int>(known - normals.begin());

        if(known == normals.end())
        {
            normals.push_back(normal);
        }
    }

    // Sectors: each group's distinct normals linked where they lie within SectorCosine of each other (a faceted curve or
    // a bevel stays one sector, which keeps the miter; only real creases split), numbered by first appearance. Each
    // sector's plane is its normals' normalised sum.
    std::vector<std::vector<int>> normalSector(vertexCount);
    std::vector<std::vector<Vector>> sectorNormals(vertexCount);

    for(std::size_t group = 0; group < vertexCount; ++group)
    {
        const std::vector<Vector>& normals = groupNormals[group];

        if(adjacency.weldedVertex[group] != group || normals.empty())
        {
            continue;
        }

        std::vector<int> label(normals.size());

        for(std::size_t index = 0; index < normals.size(); ++index)
        {
            label[index] = static_cast<int>(index);
        }

        // Union by relabelling (a handful of normals per group).
        for(std::size_t first = 0; first < normals.size(); ++first)
        {
            for(std::size_t second = first + 1; second < normals.size(); ++second)
            {
                if(Dot(normals[first], normals[second]) < MeshDisplacementSectors::SectorCosine ||
                    label[first] == label[second])
                {
                    continue;
                }

                const int from = (std::max)(label[first], label[second]);
                const int to = (std::min)(label[first], label[second]);

                for(int& entry : label)
                {
                    entry = entry == from ? to : entry;
                }
            }
        }

        std::vector<int>& sectorOf = normalSector[group];
        std::vector<Vector>& planes = sectorNormals[group];
        std::vector<int> number(normals.size(), -1);
        sectorOf.resize(normals.size());

        for(std::size_t index = 0; index < normals.size(); ++index)
        {
            const int root = label[index];

            if(number[static_cast<std::size_t>(root)] < 0)
            {
                number[static_cast<std::size_t>(root)] = static_cast<int>(planes.size());
                planes.push_back(Vector{});
            }

            const int sector = number[static_cast<std::size_t>(root)];
            sectorOf[index] = sector;

            for(int k = 0; k < 3; ++k)
            {
                planes[static_cast<std::size_t>(sector)][k] += normals[index][k];
            }
        }

        for(Vector& plane : planes)
        {
            const double length = Length(plane);

            for(double& component : plane)
            {
                component = length > 1.0e-12 ? component / length : 0.0;
            }
        }
    }

    // Per group of 2 to MaximumSectors sectors: each sector's share w_i of the sectors' miter (sum_i w_i = the miter,
    // n_j . w_i = [i == j] where the planes are independent): w_i = A+ n_i with A = sum n n^T, through its eigen
    // decomposition as SolveMiter (A+ drops the directions the planes barely constrain). Scaled back as the miter is.
    std::vector<std::array<Vector, MeshDisplacementSectors::MaximumSectors>> groupShares(vertexCount);

    for(std::size_t group = 0; group < vertexCount; ++group)
    {
        const std::vector<Vector>& normals = sectorNormals[group];

        if(normals.size() < 2 || normals.size() > MeshDisplacementSectors::MaximumSectors)
        {
            continue;
        }

        double matrix[3][3] = {};

        for(const Vector& normal : normals)
        {
            for(int row = 0; row < 3; ++row)
            {
                for(int column = 0; column < 3; ++column)
                {
                    matrix[row][column] += normal[row] * normal[column];
                }
            }
        }

        double eigenvectors[3][3] = {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}};
        SymmetricEigen(matrix, eigenvectors);
        const double largest = (std::max)({matrix[0][0], matrix[1][1], matrix[2][2]});
        Vector miter{};
        double clamp = 1.0;

        for(std::size_t index = 0; index < normals.size(); ++index)
        {
            Vector share{};

            for(int axis = 0; axis < 3; ++axis)
            {
                const double eigenvalue = matrix[axis][axis];

                if(!(eigenvalue > 1.0e-3 * largest))
                {
                    continue;
                }

                const Vector eigenvector{eigenvectors[0][axis], eigenvectors[1][axis], eigenvectors[2][axis]};
                const double coefficient = Dot(eigenvector, normals[index]) / eigenvalue;

                for(int k = 0; k < 3; ++k)
                {
                    share[k] += coefficient * eigenvector[k];
                }
            }

            groupShares[group][index] = share;
            const double length = Length(share);

            if(length > MeshDisplacementAdjacency::MaximumDirectionLength)
            {
                clamp = (std::min)(clamp, MeshDisplacementAdjacency::MaximumDirectionLength / length);
            }

            for(int k = 0; k < 3; ++k)
            {
                miter[k] += share[k];
            }
        }

        // The length clamp (of the miter and of every share) shortens every share alike.
        const double length = Length(miter);

        if(length > MeshDisplacementAdjacency::MaximumDirectionLength)
        {
            clamp = (std::min)(clamp, MeshDisplacementAdjacency::MaximumDirectionLength / length);
        }

        for(std::size_t index = 0; index < normals.size(); ++index)
        {
            for(int k = 0; k < 3; ++k)
            {
                groupShares[group][index][k] *= clamp * inverse[k];
            }
        }
    }

    sectors.directions.resize(vertexCount * 3);
    sectors.slots.assign(vertexCount, 0u);
    sectors.reach.assign(vertexCount, 0.0f);

    for(std::size_t vertex = 0; vertex < vertexCount; ++vertex)
    {
        const std::uint32_t group = adjacency.weldedVertex[vertex];
        const std::size_t count = sectorNormals[group].size();
        float* destination = &sectors.directions[vertex * 3];

        if(count < 2 || count > MeshDisplacementSectors::MaximumSectors || vertexNormal[vertex] < 0)
        {
            // One sector (or a vertex without a normal): the group's miter, as before.
            std::memcpy(destination, &miters[vertex * 4], 3 * sizeof(float));
            continue;
        }

        const int sector = normalSector[group][static_cast<std::size_t>(vertexNormal[vertex])];
        const Vector& share = groupShares[group][static_cast<std::size_t>(sector)];
        destination[0] = static_cast<float>(share[0]);
        destination[1] = static_cast<float>(share[1]);
        destination[2] = static_cast<float>(share[2]);
        sectors.slots[vertex] = static_cast<std::uint8_t>(sector);
        double reach = 0.0;

        for(std::size_t other = 0; other < count; ++other)
        {
            reach += other == static_cast<std::size_t>(sector) ? 0.0 : Length(groupShares[group][other]);
        }

        sectors.reach[vertex] = static_cast<float>(reach);
    }

    return sectors;
}
