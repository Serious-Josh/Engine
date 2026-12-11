#include "assets/MeshWind.h"

#include "assets/ImportedMesh.h"
#include "Renderer/Vertex.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <unordered_map>

namespace
{
    std::uint32_t Pack(float red, float green, float blue, float alpha)
    {
        const auto byte = [](float value)
        {
            return static_cast<std::uint32_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
        };

        return byte(red) | (byte(green) << 8) | (byte(blue) << 16) | (byte(alpha) << 24);
    }

    std::uint32_t Hash(std::uint32_t value)
    {
        value ^= value >> 16;
        value *= 0x7FEB352Du;
        value ^= value >> 15;
        value *= 0x846CA68Bu;
        value ^= value >> 16;
        return value;
    }

    struct Extent
    {
        float minimum[3] = {0.0f, 0.0f, 0.0f};
        float maximum[3] = {0.0f, 0.0f, 0.0f};

        float Size(int axis) const
        {
            return maximum[axis] - minimum[axis];
        }
    };

    Extent Measure(const std::vector<Vertex>& vertices)
    {
        Extent extent;

        for(int axis = 0; axis < 3; ++axis)
        {
            extent.minimum[axis] = vertices.empty() ? 0.0f : vertices[0].position[axis];
            extent.maximum[axis] = extent.minimum[axis];
        }

        for(const Vertex& vertex : vertices)
        {
            for(int axis = 0; axis < 3; ++axis)
            {
                extent.minimum[axis] = (std::min)(extent.minimum[axis], vertex.position[axis]);
                extent.maximum[axis] = (std::max)(extent.maximum[axis], vertex.position[axis]);
            }
        }

        return extent;
    }

    // Connected pieces of the surface (triangles sharing a position, welded on a grid of 1/4096 of the mesh's size, belong
    // to one piece): a leaf card, a needle cluster, a branch. Returns each vertex's piece.
    std::vector<std::uint32_t> FindPieces(const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices,
        const Extent& extent)
    {
        const float size = (std::max)({extent.Size(0), extent.Size(1), extent.Size(2), 1.0e-6f});
        const float cell = size / 4096.0f;
        std::vector<std::uint32_t> welded(vertices.size());
        std::unordered_map<std::uint64_t, std::uint32_t> positions;
        positions.reserve(vertices.size());

        for(std::size_t index = 0; index < vertices.size(); ++index)
        {
            std::uint64_t key = 0;

            for(int axis = 0; axis < 3; ++axis)
            {
                const auto quantized = static_cast<std::int64_t>(std::floor((vertices[index].position[axis] -
                    extent.minimum[axis]) / cell));
                key = key * 8191u + static_cast<std::uint64_t>(quantized & 0x1FFFFF);
            }

            welded[index] = positions.try_emplace(key, static_cast<std::uint32_t>(index)).first->second;
        }

        std::vector<std::uint32_t> parent(vertices.size());
        std::iota(parent.begin(), parent.end(), 0u);

        const auto find = [&](std::uint32_t vertex)
        {
            while(parent[vertex] != vertex)
            {
                parent[vertex] = parent[parent[vertex]];
                vertex = parent[vertex];
            }

            return vertex;
        };

        const auto join = [&](std::uint32_t a, std::uint32_t b)
        {
            a = find(welded[a]);
            b = find(welded[b]);

            if(a != b)
            {
                parent[(std::max)(a, b)] = (std::min)(a, b);
            }
        };

        for(std::size_t triangle = 0; triangle + 2 < indices.size(); triangle += 3)
        {
            join(indices[triangle], indices[triangle + 1]);
            join(indices[triangle + 1], indices[triangle + 2]);
        }

        std::vector<std::uint32_t> pieces(vertices.size());

        for(std::size_t index = 0; index < vertices.size(); ++index)
        {
            pieces[index] = find(welded[index]);
        }

        return pieces;
    }

    // Below this height (metres) a mesh may be a small plant without leaves its levels detect (LooksLikeSmallPlant).
    constexpr float SmallPlantHeight = 1.5f;

    // A small plant the levels did not detect (too few triangles or leaves for them: a grass clump, a fern, a weed): five or
    // more separate pieces, none holding half the mesh, and a good share of its vertices on thin pieces (blades, fronds,
    // leaves: their normals keep to one axis, as a card's do, unlike a box's or a rock's). Measured on the Foliage scene's
    // plants (5 to 209 pieces, the largest at most a quarter, 30 to 86% thin) and rocks (one piece).
    bool LooksLikeSmallPlant(const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices, const Extent& extent)
    {
        const std::vector<std::uint32_t> pieces = FindPieces(vertices, indices, extent);
        std::unordered_map<std::uint32_t, std::array<double, 7>> found;

        for(std::size_t index = 0; index < vertices.size(); ++index)
        {
            std::array<double, 7>& piece = found[pieces[index]];
            const float* n = vertices[index].normal;
            piece[0] += n[0] * n[0];
            piece[1] += n[1] * n[1];
            piece[2] += n[2] * n[2];
            piece[3] += n[0] * n[1];
            piece[4] += n[0] * n[2];
            piece[5] += n[1] * n[2];
            piece[6] += 1.0;
        }

        if(found.size() < 5)
        {
            return false;
        }

        double largest = 0.0;
        double thin = 0.0;

        for(const auto& [id, piece] : found)
        {
            largest = (std::max)(largest, piece[6]);

            // The normals' main direction's share (power iteration on their second moments): 1 for a card, 1/3 for a box.
            const double trace = piece[0] + piece[1] + piece[2];
            double direction[3] = {0.577, 0.577, 0.577};
            double share = 0.0;

            for(int step = 0; step < 12 && trace > 0.0; ++step)
            {
                const double next[3] = {piece[0] * direction[0] + piece[3] * direction[1] + piece[4] * direction[2],
                    piece[3] * direction[0] + piece[1] * direction[1] + piece[5] * direction[2],
                    piece[4] * direction[0] + piece[5] * direction[1] + piece[2] * direction[2]};
                const double length = std::sqrt(next[0] * next[0] + next[1] * next[1] + next[2] * next[2]);

                if(!(length > 0.0))
                {
                    break;
                }

                share = length / trace;
                direction[0] = next[0] / length;
                direction[1] = next[1] / length;
                direction[2] = next[2] / length;
            }

            if(share >= 0.7)
            {
                thin += piece[6];
            }
        }

        const double total = static_cast<double>(vertices.size());
        return found.size() >= 5 && largest < 0.5 * total && thin >= 0.3 * total;
    }

    // Foliage: the branches bend by a function of position the renderer evaluates (so a tree split into trunk, branch and
    // leaf meshes, and every level of each, bends as one); the stream adds what position alone cannot say: which vertices
    // belong to small pieces (leaves, needle clusters) that flutter, how far from where each is attached, and each piece's
    // own phase.
    std::vector<std::uint32_t> AnalyzeFoliage(const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices)
    {
        const Extent extent = Measure(vertices);
        const float size = (std::max)({extent.Size(0), extent.Size(1), extent.Size(2), 1.0e-6f});
        const std::vector<std::uint32_t> pieces = FindPieces(vertices, indices, extent);

        // The trunk's axis: the centre of the lowest twentieth of the mesh.
        const float lowLimit = extent.minimum[1] + 0.05f * extent.Size(1);
        double axisX = 0.0;
        double axisZ = 0.0;
        std::size_t lowCount = 0;

        for(const Vertex& vertex : vertices)
        {
            if(vertex.position[1] <= lowLimit)
            {
                axisX += vertex.position[0];
                axisZ += vertex.position[2];
                ++lowCount;
            }
        }

        axisX = lowCount > 0 ? axisX / double(lowCount) : 0.5 * (extent.minimum[0] + extent.maximum[0]);
        axisZ = lowCount > 0 ? axisZ / double(lowCount) : 0.5 * (extent.minimum[2] + extent.maximum[2]);

        const auto radial = [&](const Vertex& vertex)
        {
            const double x = vertex.position[0] - axisX;
            const double z = vertex.position[2] - axisZ;
            return static_cast<float>(std::sqrt(x * x + z * z));
        };

        // Per piece: where it is attached (its vertex nearest the trunk's axis) and how far it reaches from there.
        struct Piece
        {
            std::uint32_t attachment = UINT32_MAX;
            float attachmentRadius = 0.0f;
            float reach = 0.0f;
        };

        std::unordered_map<std::uint32_t, Piece> found;

        for(std::size_t index = 0; index < vertices.size(); ++index)
        {
            Piece& piece = found[pieces[index]];
            const float radius = radial(vertices[index]);

            if(piece.attachment == UINT32_MAX || radius < piece.attachmentRadius)
            {
                piece.attachment = static_cast<std::uint32_t>(index);
                piece.attachmentRadius = radius;
            }
        }

        const auto distance = [&](std::size_t a, std::size_t b)
        {
            const float x = vertices[a].position[0] - vertices[b].position[0];
            const float y = vertices[a].position[1] - vertices[b].position[1];
            const float z = vertices[a].position[2] - vertices[b].position[2];
            return std::sqrt(x * x + y * y + z * z);
        };

        for(std::size_t index = 0; index < vertices.size(); ++index)
        {
            Piece& piece = found[pieces[index]];
            piece.reach = (std::max)(piece.reach, distance(index, piece.attachment));
        }

        // A leaf: a piece smaller than a twelfth of the mesh. The trunk and whole branches do not flutter.
        const float leafReach = size / 12.0f;
        std::vector<std::uint32_t> stream(vertices.size());

        // The branch bend weight. The renderer bobs branches by how far out from the plant's axis they are (by position, so
        // the parts of a split plant bob together); a mesh of pieces bobs fully (1). A mesh of one piece, or without a base
        // to find a trunk from (a blade of grass, a lone branch), has no branches to bob about its axis: it falls back to its
        // height squared, so its tip moves and its root holds.
        const bool fallback = found.size() <= 1 || lowCount == 0;
        const float height = (std::max)(extent.Size(1), 1.0e-6f);

        for(std::size_t index = 0; index < vertices.size(); ++index)
        {
            const Piece& piece = found[pieces[index]];
            const bool leaf = piece.reach > 0.0f && piece.reach <= leafReach;
            const float flutter = leaf ? distance(index, piece.attachment) / piece.reach : 0.0f;
            const float phase = static_cast<float>(Hash(pieces[index] * 2654435761u + 0x9E37u) & 0xFFu) / 255.0f;
            float bend = 1.0f;

            if(fallback)
            {
                const float up = std::clamp((vertices[index].position[1] - extent.minimum[1]) / height, 0.0f, 1.0f);
                bend = up * up;
            }

            stream[index] = Pack(bend, flutter, phase, 1.0f);
        }

        return stream;
    }

    // ClothRipple: the distance from the fixed side across the cloth (0 to 1) drives both the ripple's weight and the
    // travelling wave's coordinate.
    std::vector<std::uint32_t> AnalyzeCloth(MeshWindAnchor anchor, const std::vector<Vertex>& vertices)
    {
        const Extent extent = Measure(vertices);
        std::vector<std::uint32_t> stream(vertices.size());

        for(std::size_t index = 0; index < vertices.size(); ++index)
        {
            const float* position = vertices[index].position;

            const auto across = [&](int axis, bool fromMaximum)
            {
                const float size = (std::max)(extent.Size(axis), 1.0e-6f);
                const float offset = fromMaximum ? extent.maximum[axis] - position[axis] : position[axis] - extent.minimum[axis];
                return std::clamp(offset / size, 0.0f, 1.0f);
            };

            float distance = 0.0f;

            switch(anchor)
            {
            case MeshWindAnchor::Top:
                distance = across(1, true);
                break;
            case MeshWindAnchor::Back:
                distance = across(2, false);
                break;
            case MeshWindAnchor::Front:
                distance = across(2, true);
                break;
            case MeshWindAnchor::Left:
                distance = across(0, false);
                break;
            case MeshWindAnchor::Right:
                distance = across(0, true);
                break;
            }

            // The weight rises a little faster than linearly: the fixed edge stays put, the free half moves most.
            const float ripple = std::pow(distance, 1.25f);
            stream[index] = Pack(ripple, distance * distance, 0.0f, distance);
        }

        return stream;
    }
}

namespace MeshWind
{
    std::vector<std::uint32_t> Analyze(const MeshWindParameters& parameters, const std::vector<Vertex>& vertices,
        const std::vector<std::uint32_t>& indices, const std::vector<std::uint32_t>& colors)
    {
        if(vertices.empty() || !Deforms(parameters.profile))
        {
            return {};
        }

        if(parameters.profile == MeshWindProfile::ClothRipple)
        {
            return AnalyzeCloth(parameters.anchor, vertices);
        }

        // The vertex colour override: R branch bend, G flutter, B phase, as painted.
        if(parameters.fromVertexColors && colors.size() == vertices.size())
        {
            std::vector<std::uint32_t> stream(colors.size());

            for(std::size_t index = 0; index < colors.size(); ++index)
            {
                stream[index] = (colors[index] & 0x00FFFFFFu) | 0xFF000000u;
            }

            return stream;
        }

        return AnalyzeFoliage(vertices, indices);
    }

    MeshWindParameters Resolve(const MeshWindParameters& parameters, const ImportedMesh& mesh)
    {
        if(parameters.profile != MeshWindProfile::Auto)
        {
            return parameters;
        }

        MeshWindParameters resolved = parameters;
        resolved.profile = MeshWindProfile::None;

        if(mesh.vertices.empty())
        {
            return resolved;
        }

        // Ground cover (leaf litter, moss carpets: far wider than tall) lies still.
        const Extent extent = Measure(mesh.vertices);
        const float height = extent.Size(1);

        if(height < 0.15f * (std::max)(extent.Size(0), extent.Size(2)))
        {
            return resolved;
        }

        // Foliage is what the levels thinned leaves of (their morph), or a small plant they had too little to detect.
        const bool leaves = !mesh.levelMorph.empty() ||
            std::any_of(mesh.coarserLevels.begin(), mesh.coarserLevels.end(), [](const ImportedMeshLevel& level)
                { return !level.levelMorph.empty(); });

        if(!leaves && !(height < SmallPlantHeight && LooksLikeSmallPlant(mesh.vertices, mesh.indices, extent)))
        {
            return resolved;
        }

        // The kind from its size (metres) and shape: low plants are grass, small ones bushes; a tree whose crown narrows
        // towards its top (its upper third much slimmer than its middle) is a conifer.
        MeshWindKind kind = MeshWindKind::Tree;

        if(height < 0.6f)
        {
            kind = MeshWindKind::Grass;
        }
        else if(height < 2.5f)
        {
            kind = MeshWindKind::Bush;
        }
        else
        {
            const float centreX = 0.5f * (extent.minimum[0] + extent.maximum[0]);
            const float centreZ = 0.5f * (extent.minimum[2] + extent.maximum[2]);
            float upper = 0.0f;
            float middle = 0.0f;

            for(const Vertex& vertex : mesh.vertices)
            {
                const float up = (vertex.position[1] - extent.minimum[1]) / height;
                const float x = vertex.position[0] - centreX;
                const float z = vertex.position[2] - centreZ;
                const float radius = std::sqrt(x * x + z * z);

                if(up > 2.0f / 3.0f)
                {
                    upper = (std::max)(upper, radius);
                }
                else if(up > 1.0f / 3.0f)
                {
                    middle = (std::max)(middle, radius);
                }
            }

            if(middle > 0.0f && upper < 0.55f * middle)
            {
                kind = MeshWindKind::Conifer;
            }
        }

        resolved.profile = MeshWindProfile::Foliage;
        return Preset(resolved, kind);
    }

    void AnalyzeMesh(const MeshWindParameters& parameters, ImportedMesh& mesh)
    {
        const MeshWindParameters resolved = Resolve(parameters, mesh);
        mesh.wind = resolved;
        mesh.windStream = Analyze(resolved, mesh.vertices, mesh.indices, mesh.vertexColors);

        for(ImportedMeshLevel& level : mesh.coarserLevels)
        {
            level.windStream = Analyze(resolved, level.vertices, level.indices, level.vertexColors);
        }
    }
}
