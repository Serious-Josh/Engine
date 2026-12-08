#include "assets/MeshLevelGeneration.h"

#include "assets/CookedMesh.h"

#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <numeric>
#include <utility>

// Foliage levels. Edge collapse cannot reduce leaves below a few triangles each, because every leaf is a separate piece. So
// besides simplifying, the coarser levels remove leaves: neighbours are paired, the larger one stays and grows to cover both
// areas, which keeps the crown as dense as it was. Everything else (trunk, branches) is only simplified.

namespace
{
    constexpr std::size_t ThinningRounds = 4;

    // A leaf: a separate piece with at most this many triangles, this share of the mesh's diagonal across, and this flat
    // (1: a plane, 0.5: a tube, 0.33: a ball).
    constexpr std::size_t MaximumLeafTriangles = 256;
    constexpr float MaximumLeafShare = 0.25f;
    constexpr double MinimumLeafFlatness = 0.75;
    // Crossed cards are less flat, but have too few triangles to be anything else.
    constexpr std::size_t MaximumCardTriangles = 8;

    // A mesh looks like foliage if one of its submeshes has this many leaves with this share of its triangles, and at most
    // this share of the leaf area faces the three most common directions (windows and tiles face few).
    constexpr std::size_t MinimumLeaves = 32;
    constexpr double MinimumLeafTriangleShare = 0.6;
    constexpr double MaximumCommonDirectionShare = 0.6;

    struct LevelPlan
    {
        // In leaf diameters. The level is drawn once this is a pixel.
        float error;
        // How often the leaves have been halved.
        std::size_t rounds;
    };

    // Each halving comes with a 1.41 times larger error, so the surviving (larger) leaves stay about 5 pixels across.
    constexpr std::array<LevelPlan, CookedMesh::V1::MaximumCoarserLevels> LevelPlans{{{1.0f / 32.0f, 0}, {1.0f / 16.0f, 0},
        {1.0f / 8.0f, 0}, {1.0f / 4.0f, 1}, {0.354f, 2}, {0.5f, 3}, {0.707f, 4}}};

    struct Piece
    {
        std::size_t triangles = 0;
        std::array<float, 3> low{};
        std::array<float, 3> high{};
        double area = 0.0;
        // Sum of area times the unit normal's outer product: xx, yy, zz, xy, xz, yz.
        std::array<double, 6> spread{};

        bool leaf = false;
        // The leaf's size after each thinning round, relative to level 0; 0 once it is removed.
        std::array<float, ThinningRounds + 1> scale{};

        std::array<float, 3> Centre() const
        {
            return {0.5f * (low[0] + high[0]), 0.5f * (low[1] + high[1]), 0.5f * (low[2] + high[2])};
        }

        float Diameter() const
        {
            return std::hypot(high[0] - low[0], high[1] - low[1], high[2] - low[2]);
        }
    };

    // The separate pieces of one submesh.
    struct SubmeshPieces
    {
        std::vector<Piece> pieces;
        // The piece of each vertex the submesh uses.
        std::vector<std::uint32_t> pieceOfVertex;
    };

    // The most area-weighted common normal direction of a piece, and how much of the area faces it (its flatness).
    std::pair<std::array<double, 3>, double> MainDirection(const Piece& piece)
    {
        const auto& s = piece.spread;
        // Power iteration, from the longest row.
        std::array<double, 3> direction{s[0], s[3], s[4]};

        if(s[1] > s[0] && s[1] >= s[2])
        {
            direction = {s[3], s[1], s[5]};
        }
        else if(s[2] > s[0])
        {
            direction = {s[4], s[5], s[2]};
        }

        double largest = 0.0;

        for(int iteration = 0; iteration < 16; ++iteration)
        {
            const double length = std::hypot(direction[0], direction[1], direction[2]);

            if(!(length > 0.0))
            {
                return {{0.0, 1.0, 0.0}, 0.0};
            }

            const std::array<double, 3> d{direction[0] / length, direction[1] / length, direction[2] / length};
            direction = {s[0] * d[0] + s[3] * d[1] + s[4] * d[2], s[3] * d[0] + s[1] * d[1] + s[5] * d[2],
                s[4] * d[0] + s[5] * d[1] + s[2] * d[2]};
            largest = std::hypot(direction[0], direction[1], direction[2]);
        }

        for(double& value : direction)
        {
            value /= largest;
        }

        return {direction, largest / piece.area};
    }

    std::uint32_t Root(std::vector<std::uint32_t>& parents, std::uint32_t vertex)
    {
        while(parents[vertex] != vertex)
        {
            parents[vertex] = parents[parents[vertex]];
            vertex = parents[vertex];
        }

        return vertex;
    }

    // `welded` maps each vertex to the first one at the same position.
    SubmeshPieces FindSubmeshPieces(const ImportedMesh& mesh, const MeshSubmesh& submesh, const std::vector<unsigned int>& welded,
        float maximumDiameter)
    {
        std::vector<std::uint32_t> parents(mesh.vertices.size());
        std::iota(parents.begin(), parents.end(), 0u);
        const std::uint32_t* const indices = mesh.indices.data() + submesh.firstIndex;

        for(std::size_t i = 0; i < submesh.indexCount; i += 3)
        {
            const std::uint32_t first = Root(parents, welded[indices[i]]);
            parents[Root(parents, welded[indices[i + 1]])] = first;
            parents[Root(parents, welded[indices[i + 2]])] = Root(parents, first);
        }

        constexpr std::uint32_t None = (std::numeric_limits<std::uint32_t>::max)();
        SubmeshPieces result;
        result.pieceOfVertex.assign(mesh.vertices.size(), None);
        std::vector<std::uint32_t> pieceOfRoot(mesh.vertices.size(), None);

        for(std::size_t i = 0; i < submesh.indexCount; i += 3)
        {
            std::uint32_t& index = pieceOfRoot[Root(parents, welded[indices[i]])];

            if(index == None)
            {
                index = static_cast<std::uint32_t>(result.pieces.size());
                Piece& added = result.pieces.emplace_back();
                added.low.fill((std::numeric_limits<float>::max)());
                added.high.fill(std::numeric_limits<float>::lowest());
            }

            Piece& piece = result.pieces[index];
            ++piece.triangles;

            for(std::size_t corner = 0; corner < 3; ++corner)
            {
                const std::uint32_t vertex = indices[i + corner];
                result.pieceOfVertex[vertex] = index;

                for(std::size_t axis = 0; axis < 3; ++axis)
                {
                    piece.low[axis] = (std::min)(piece.low[axis], mesh.vertices[vertex].position[axis]);
                    piece.high[axis] = (std::max)(piece.high[axis], mesh.vertices[vertex].position[axis]);
                }
            }

            const auto& p = mesh.vertices[indices[i]].position;
            const auto& q = mesh.vertices[indices[i + 1]].position;
            const auto& r = mesh.vertices[indices[i + 2]].position;
            const double u[3] = {double(q[0]) - p[0], double(q[1]) - p[1], double(q[2]) - p[2]};
            const double v[3] = {double(r[0]) - p[0], double(r[1]) - p[1], double(r[2]) - p[2]};
            const double n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
            const double twiceArea = std::hypot(n[0], n[1], n[2]);

            if(!(twiceArea > 0.0))
            {
                continue;
            }

            const double weight = 0.5 / twiceArea;
            piece.area += 0.5 * twiceArea;
            piece.spread[0] += weight * n[0] * n[0];
            piece.spread[1] += weight * n[1] * n[1];
            piece.spread[2] += weight * n[2] * n[2];
            piece.spread[3] += weight * n[0] * n[1];
            piece.spread[4] += weight * n[0] * n[2];
            piece.spread[5] += weight * n[1] * n[2];
        }

        for(Piece& piece : result.pieces)
        {
            piece.leaf = piece.triangles <= MaximumLeafTriangles && piece.area > 0.0 && piece.Diameter() <= maximumDiameter &&
                (piece.triangles <= MaximumCardTriangles || MainDirection(piece).second >= MinimumLeafFlatness);
        }

        return result;
    }

    bool LooksLikeLeaves(const SubmeshPieces& submesh)
    {
        std::size_t triangles = 0;
        std::size_t leafTriangles = 0;
        std::size_t leaves = 0;
        double area = 0.0;
        // By the main direction's largest axis, and steps along each of the other two; opposite directions are one. Narrow
        // steps (about 5 degrees), because leaves that all face up still differ by more, unlike tiles.
        constexpr std::size_t Steps = 16;
        std::array<double, 3 * Steps * Steps> facing{};

        for(const Piece& piece : submesh.pieces)
        {
            triangles += piece.triangles;

            if(!piece.leaf)
            {
                continue;
            }

            ++leaves;
            leafTriangles += piece.triangles;
            area += piece.area;

            const std::array<double, 3> direction = MainDirection(piece).first;
            std::size_t axis = 0;

            for(std::size_t candidate = 1; candidate < 3; ++candidate)
            {
                if(std::abs(direction[candidate]) > std::abs(direction[axis]))
                {
                    axis = candidate;
                }
            }

            const auto step = [&](std::size_t other)
            {
                return static_cast<std::size_t>(std::clamp((direction[other] / direction[axis] + 1.0) * (0.5 * Steps), 0.0, Steps - 1.0));
            };

            facing[(axis * Steps + step((axis + 1) % 3)) * Steps + step((axis + 2) % 3)] += piece.area;
        }

        std::partial_sort(facing.begin(), facing.begin() + 3, facing.end(), std::greater<>());
        return leaves >= MinimumLeaves && double(leafTriangles) >= MinimumLeafTriangleShare * double(triangles) &&
            facing[0] + facing[1] + facing[2] <= MaximumCommonDirectionShare * area;
    }

    // The position along a Morton curve, so neighbours on the curve are neighbours in space.
    std::uint32_t MortonCode(const std::array<float, 3>& point, const ImportedMesh& mesh)
    {
        const float low[3] = {mesh.boundsMin.x, mesh.boundsMin.y, mesh.boundsMin.z};
        const float high[3] = {mesh.boundsMax.x, mesh.boundsMax.y, mesh.boundsMax.z};
        std::uint32_t code = 0;

        for(std::size_t axis = 0; axis < 3; ++axis)
        {
            const float size = (std::max)(high[axis] - low[axis], (std::numeric_limits<float>::min)());
            const auto cell = static_cast<std::uint32_t>(std::clamp((point[axis] - low[axis]) / size, 0.0f, 1.0f) * 1023.0f);

            for(std::uint32_t bit = 0; bit < 10; ++bit)
            {
                code |= ((cell >> bit) & 1u) << (bit * 3 + axis);
            }
        }

        return code;
    }

    // Decides which leaves each round removes, and how large the others become (Piece::scale).
    void PlanThinning(const ImportedMesh& mesh, SubmeshPieces& submesh)
    {
        struct Leaf
        {
            std::uint32_t code;
            std::uint32_t piece;
            double coveredArea;
        };

        std::vector<Leaf> leaves;

        for(std::uint32_t i = 0; i < submesh.pieces.size(); ++i)
        {
            Piece& piece = submesh.pieces[i];

            if(piece.leaf)
            {
                piece.scale[0] = 1.0f;
                leaves.push_back({MortonCode(piece.Centre(), mesh), i, piece.area});
            }
        }

        std::sort(leaves.begin(), leaves.end(), [](const Leaf& a, const Leaf& b)
        {
            return std::pair(a.code, a.piece) < std::pair(b.code, b.piece);
        });

        for(std::size_t round = 1; round <= ThinningRounds; ++round)
        {
            std::vector<Leaf> kept;
            kept.reserve(leaves.size() / 2 + 1);

            for(std::size_t i = 0; i < leaves.size(); i += 2)
            {
                Leaf leaf = leaves[i];

                if(i + 1 < leaves.size())
                {
                    const Leaf& other = leaves[i + 1];
                    const double covered = leaf.coveredArea + other.coveredArea;
                    leaf = other.coveredArea > leaf.coveredArea ? other : leaf;
                    leaf.coveredArea = covered;
                }

                Piece& piece = submesh.pieces[leaf.piece];
                piece.scale[round] = static_cast<float>(std::sqrt(leaf.coveredArea / piece.area));
                kept.push_back(leaf);
            }

            leaves = std::move(kept);
        }
    }

    // A level under construction: what its morph to the next level needs.
    struct VertexSource
    {
        std::uint32_t submesh;
        std::uint32_t piece;
    };

    struct BuiltLevel
    {
        ImportedMeshLevel level;
        std::vector<VertexSource> sources;
    };

    // The size of each of a submesh's leaves at a level whose leaf triangles are `indices`: as large as thinning makes it, and
    // larger again by what simplification took off its area. 0 for a leaf with nothing left.
    std::vector<float> LeafScales(const ImportedMesh& mesh, const SubmeshPieces& submesh,
        const std::vector<std::uint32_t>& indices, std::size_t rounds)
    {
        constexpr double MaximumLeafGrowth = 1.5;
        constexpr double MaximumGrowth = 1.3;
        std::vector<double> areas(submesh.pieces.size(), 0.0);

        for(std::size_t i = 0; i < indices.size(); i += 3)
        {
            areas[submesh.pieceOfVertex[indices[i]]] += MeshLevels::Generation::TriangleArea(mesh.vertices[indices[i]],
                mesh.vertices[indices[i + 1]], mesh.vertices[indices[i + 2]]);
        }

        std::vector<float> scales(submesh.pieces.size(), 0.0f);
        double wanted = 0.0;
        double reached = 0.0;

        for(std::size_t i = 0; i < submesh.pieces.size(); ++i)
        {
            const Piece& piece = submesh.pieces[i];

            if(!piece.leaf)
            {
                continue;
            }

            wanted += piece.area * double(piece.scale[rounds]) * piece.scale[rounds];

            if(areas[i] > 0.0)
            {
                const double growth = std::clamp(std::sqrt(piece.area / areas[i]), 1.0, MaximumLeafGrowth);
                scales[i] = static_cast<float>(growth * piece.scale[rounds]);
                reached += areas[i] * double(scales[i]) * scales[i];
            }
        }

        // For the leaves that are gone altogether.
        const double growth = reached > 0.0 ? std::clamp(std::sqrt(wanted / reached), 1.0, MaximumGrowth) : 1.0;

        for(float& scale : scales)
        {
            scale *= static_cast<float>(growth);
        }

        return scales;
    }

    BuiltLevel BuildLevel(const ImportedMesh& mesh, const std::vector<SubmeshPieces>& submeshes,
        const MeshLevels::Generation::Pieces& wholePieces, float error, std::size_t rounds)
    {
        constexpr std::uint32_t None = (std::numeric_limits<std::uint32_t>::max)();
        constexpr unsigned int leafOptions = meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute;
        constexpr unsigned int woodOptions = leafOptions | meshopt_SimplifyPrune;
        // Half the error, because a leaf's outline shows more than a branch's. The surviving leaves grow, and their deviation
        // with them.
        const float leafError = 0.5f * error * std::exp2(-0.5f * static_cast<float>(rounds));
        BuiltLevel built;
        ImportedMeshLevel& level = built.level;
        level.error = error;
        std::vector<std::uint32_t> vertexSources;

        for(std::size_t s = 0; s < submeshes.size(); ++s)
        {
            const MeshSubmesh& submesh = mesh.metadata.submeshes[s];
            const SubmeshPieces& pieces = submeshes[s];
            std::vector<std::uint32_t> wood;
            std::vector<std::uint32_t> leaves;

            for(std::size_t i = submesh.firstIndex; i < std::size_t(submesh.firstIndex) + submesh.indexCount; i += 3)
            {
                const Piece& piece = pieces.pieces[pieces.pieceOfVertex[mesh.indices[i]]];

                if(piece.leaf && piece.scale[rounds] == 0.0f)
                {
                    continue;
                }

                auto& part = piece.leaf ? leaves : wood;
                part.insert(part.end(), mesh.indices.begin() + i, mesh.indices.begin() + i + 3);
            }

            float ignored = 0.0f;
            std::vector<std::uint32_t> source = wood.empty() ? std::vector<std::uint32_t>{} :
                MeshLevels::Generation::Simplify(mesh, wood, 0, error, woodOptions, ignored);

            std::vector<float> leafScales;

            if(!leaves.empty())
            {
                const auto simplified = MeshLevels::Generation::Simplify(mesh, leaves, 0, leafError, leafOptions, ignored);
                source.insert(source.end(), simplified.begin(), simplified.end());
                leafScales = LeafScales(mesh, pieces, simplified, rounds);
            }

            const std::size_t firstIndex = level.indices.size();
            std::vector<std::uint32_t> placed(mesh.vertices.size(), None);

            const auto place = [&](std::uint32_t vertex)
            {
                if(placed[vertex] != None)
                {
                    return placed[vertex];
                }

                placed[vertex] = static_cast<std::uint32_t>(level.vertices.size());
                const std::uint32_t pieceIndex = pieces.pieceOfVertex[vertex];
                const Piece& piece = pieces.pieces[pieceIndex];
                Vertex moved = mesh.vertices[vertex];

                if(piece.leaf)
                {
                    const std::array<float, 3> centre = piece.Centre();

                    for(std::size_t axis = 0; axis < 3; ++axis)
                    {
                        moved.position[axis] = centre[axis] + (moved.position[axis] - centre[axis]) * leafScales[pieceIndex];
                    }
                }

                level.vertices.push_back(moved);
                built.sources.push_back({static_cast<std::uint32_t>(s), pieceIndex});
                vertexSources.push_back(vertex);

                if(!mesh.vertexColors.empty())
                {
                    level.vertexColors.push_back(mesh.vertexColors[vertex]);
                }

                return placed[vertex];
            };

            for(const std::uint32_t vertex : source)
            {
                level.indices.push_back(place(vertex));
            }

            if(level.indices.size() > firstIndex)
            {
                level.submeshes.push_back({static_cast<std::uint32_t>(firstIndex),
                    static_cast<std::uint32_t>(level.indices.size() - firstIndex), submesh.materialSlot,
                    mesh.metadata.materialSlots[submesh.materialSlot].name});
            }
        }

        MeshLevels::Generation::RestoreArea(level, vertexSources, wholePieces);
        MeshLevels::Generation::RemoveDegenerateTriangles(level);
        return built;
    }

    // How a level with `rounds` of thinning turns into one with `nextRounds` (ImportedMesh::levelMorph).
    template<typename SourceOf>
    std::vector<MeshLevelMorph> Morph(const std::vector<SubmeshPieces>& submeshes, std::size_t vertexCount, std::size_t rounds,
        std::size_t nextRounds, const SourceOf& sourceOf)
    {
        std::vector<MeshLevelMorph> morph;

        if(rounds == nextRounds)
        {
            return morph;
        }

        morph.resize(vertexCount);

        for(std::size_t vertex = 0; vertex < vertexCount; ++vertex)
        {
            const VertexSource source = sourceOf(vertex);

            if(source.piece >= submeshes[source.submesh].pieces.size())
            {
                continue;
            }

            const Piece& piece = submeshes[source.submesh].pieces[source.piece];

            if(piece.leaf)
            {
                const std::array<float, 3> centre = piece.Centre();
                morph[vertex] = {{centre[0], centre[1], centre[2]}, piece.scale[nextRounds] / piece.scale[rounds]};
            }
        }

        return morph;
    }

    // Level 0's vertices: the first submesh that uses them.
    std::vector<VertexSource> FullDetailSources(const ImportedMesh& mesh, const std::vector<SubmeshPieces>& submeshes)
    {
        constexpr std::uint32_t None = (std::numeric_limits<std::uint32_t>::max)();
        std::vector<VertexSource> sources(mesh.vertices.size(), {0, None});

        for(std::uint32_t s = 0; s < submeshes.size(); ++s)
        {
            for(std::size_t vertex = 0; vertex < sources.size(); ++vertex)
            {
                if(sources[vertex].piece == None && submeshes[s].pieceOfVertex[vertex] != None)
                {
                    sources[vertex] = {s, submeshes[s].pieceOfVertex[vertex]};
                }
            }
        }

        return sources;
    }
}

namespace MeshLevels::Generation
{
    bool GenerateFoliage(ImportedMesh& mesh, const Pieces& pieces, bool detect, std::size_t geometryByteLimit)
    {
        std::vector<unsigned int> welded(mesh.vertices.size());
        meshopt_generatePositionRemap(welded.data(), mesh.vertices[0].position, mesh.vertices.size(), sizeof(Vertex));
        const float maximumDiameter = 2.0f * BoundingRadius(mesh) * MaximumLeafShare;
        std::vector<SubmeshPieces> submeshes;

        for(const MeshSubmesh& submesh : mesh.metadata.submeshes)
        {
            submeshes.push_back(FindSubmeshPieces(mesh, submesh, welded, maximumDiameter));
        }

        if(detect && std::none_of(submeshes.begin(), submeshes.end(), LooksLikeLeaves))
        {
            return false;
        }

        double leafArea = 0.0;
        double weightedDiameter = 0.0;

        for(SubmeshPieces& submesh : submeshes)
        {
            PlanThinning(mesh, submesh);

            for(const Piece& piece : submesh.pieces)
            {
                if(piece.leaf)
                {
                    leafArea += piece.area;
                    weightedDiameter += piece.area * piece.Diameter();
                }
            }
        }

        if(!(leafArea > 0.0))
        {
            return false;
        }

        const auto leafDiameter = static_cast<float>(weightedDiameter / leafArea);
        std::vector<VertexSource> sources = FullDetailSources(mesh, submeshes);
        std::size_t bytes = GeometryBytes(mesh);
        std::size_t previousIndices = mesh.indices.size();
        std::size_t previousRounds = 0;

        for(const LevelPlan& plan : LevelPlans)
        {
            BuiltLevel built = BuildLevel(mesh, submeshes, pieces, plan.error * leafDiameter, plan.rounds);

            if(built.level.indices.empty())
            {
                break;
            }

            if(double(built.level.indices.size()) > MaximumKeptShare * double(previousIndices))
            {
                continue;
            }

            const std::size_t previousVertices = mesh.coarserLevels.empty() ? mesh.vertices.size() :
                mesh.coarserLevels.back().vertices.size();
            std::vector<MeshLevelMorph> morph = Morph(submeshes, previousVertices, previousRounds, plan.rounds,
                [&](std::size_t vertex) { return sources[vertex]; });
            bytes += GeometryBytes(built.level) + morph.size() * sizeof(MeshLevelMorph);

            if(bytes > geometryByteLimit)
            {
                break;
            }

            (mesh.coarserLevels.empty() ? mesh.levelMorph : mesh.coarserLevels.back().levelMorph) = std::move(morph);
            CalculateBounds(built.level);
            previousIndices = built.level.indices.size();
            previousRounds = plan.rounds;
            sources = std::move(built.sources);
            mesh.coarserLevels.push_back(std::move(built.level));
        }

        return true;
    }
}
