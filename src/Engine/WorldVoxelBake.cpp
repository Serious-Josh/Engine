#include "Engine/WorldVoxelBake.h"

#include "Engine/VoxelScene.h"
#include "Voxel/VoxelAcceleration.h"
#include "Voxel/VoxelBake.h"
#include "assets/ImportedMesh.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <list>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace WorldVoxelBake
{
namespace
{
    // Meshes kept for the next parts.
    constexpr std::size_t KeptMeshBytes = std::size_t{1} << 30;
    // Metres added around a box so rounding never leaves something out.
    constexpr double Slack = 0.01;

    struct Cancelled
    {
    };

    using Corner = std::array<std::int64_t, 3>;

    // Regions from `first` up to, not including, `last`.
    struct Part
    {
        Corner first;
        Corner last;

        bool Contains(const Voxel::RegionKey& key) const noexcept
        {
            return key.x >= first[0] && key.x < last[0] && key.y >= first[1] && key.y < last[1] && key.z >= first[2] && key.z < last[2];
        }
    };

    // Loads meshes as they are needed and drops those not used for longest.
    class Meshes
    {
    public:
        explicit Meshes(const LevelFiles::Project& project) : m_project(project)
        {
        }

        std::shared_ptr<const ImportedMesh> Get(const std::string& reference)
        {
            if(const auto found = m_byReference.find(reference); found != m_byReference.end())
            {
                m_kept.splice(m_kept.begin(), m_kept, found->second);
                return found->second->mesh;
            }

            auto mesh = LevelFiles::LoadMesh(m_project, reference);
            const std::size_t bytes = mesh->vertices.size() * sizeof(Vertex) + mesh->indices.size() * sizeof(mesh->indices.front());
            m_kept.push_front({reference, mesh, bytes});
            m_byReference[reference] = m_kept.begin();
            m_bytes += bytes;

            while(m_bytes > KeptMeshBytes && m_kept.size() > 1)
            {
                m_bytes -= m_kept.back().bytes;
                m_byReference.erase(m_kept.back().reference);
                m_kept.pop_back();
            }

            return mesh;
        }

    private:
        struct Kept
        {
            std::string reference;
            std::shared_ptr<const ImportedMesh> mesh;
            std::size_t bytes = 0;
        };

        const LevelFiles::Project& m_project;
        std::list<Kept> m_kept;
        std::unordered_map<std::string, std::list<Kept>::iterator> m_byReference;
        std::size_t m_bytes = 0;
    };

    // One participating object, without its geometry.
    struct Piece
    {
        std::string name;
        std::string mesh;
        Matrix4 world;
        Voxel::ObjectOrientation orientation = Voxel::ObjectOrientation::Automatic;
        std::size_t triangles = 0;
        Voxel::Point minimum{};
        Voxel::Point maximum{};
    };

    struct MeshExtent
    {
        Voxel::Point minimum;
        Voxel::Point maximum;
        std::size_t triangles = 0;
    };

    MeshExtent ExtentOf(const ImportedMesh& mesh)
    {
        constexpr double Infinity = std::numeric_limits<double>::infinity();
        MeshExtent extent{{Infinity, Infinity, Infinity}, {-Infinity, -Infinity, -Infinity}, mesh.indices.size() / 3};

        for(const Vertex& vertex : mesh.vertices)
        {
            for(std::size_t axis = 0; axis < 3; ++axis)
            {
                extent.minimum[axis] = (std::min)(extent.minimum[axis], static_cast<double>(vertex.position[axis]));
                extent.maximum[axis] = (std::max)(extent.maximum[axis], static_cast<double>(vertex.position[axis]));
            }
        }

        return extent;
    }

    void PlaceExtent(const MeshExtent& extent, Piece& piece)
    {
        for(std::size_t row = 0; row < 3; ++row)
        {
            const auto& m = piece.world.m[row];
            double low = m[3];
            double high = m[3];

            for(std::size_t axis = 0; axis < 3; ++axis)
            {
                const double a = static_cast<double>(m[axis]) * extent.minimum[axis];
                const double b = static_cast<double>(m[axis]) * extent.maximum[axis];
                low += (std::min)(a, b);
                high += (std::max)(a, b);
            }

            piece.minimum[row] = low - Slack;
            piece.maximum[row] = high + Slack;
        }
    }

    // The World's participating objects, and its division into parts.
    class Walker
    {
    public:
        // Returns false to stop.
        using Visit = std::function<bool(const Voxel::GeometrySnapshot&, const Voxel::BakeAcceleration&, const Voxel::RegionFilter&)>;

        Walker(const World& world, const Voxel::BakeSettings& settings, const std::atomic<bool>* cancel) :
            m_settings(settings), m_partTriangles(world.partTriangles), m_cancel(cancel), m_meshes(world.project)
        {
            Survey(LevelFiles::Level(world.document), world.document->name);

            for(const Level& level : world.levels)
            {
                CheckCancelled();
                Transform placement;
                placement.position = level.placement.position.ToFloat();
                placement.rotation = level.placement.rotation;
                Survey(LevelFiles::Level(world.project, level.relativePath, placement.GetModelMatrix()), level.name);
            }

            if(!m_problems.empty())
            {
                throw std::runtime_error("The World's voxel geometry cannot be read:" + m_problems);
            }

            std::vector<Voxel::Point> minimum;
            std::vector<Voxel::Point> maximum;

            for(const Piece& piece : m_pieces)
            {
                minimum.push_back(piece.minimum);
                maximum.push_back(piece.maximum);
            }

            m_tree = Voxel::BoxTree(std::move(minimum), std::move(maximum));
        }

        bool ForEachPart(const Visit& visit)
        {
            return m_pieces.empty() || Descend(Whole(), visit);
        }

    private:
        void CheckCancelled() const
        {
            if(m_cancel && m_cancel->load())
            {
                throw Cancelled{};
            }
        }

        void Survey(const LevelFiles::Level& level, const std::string& levelName)
        {
            for(const LevelFiles::Level::Object& placed : level.Objects())
            {
                const SceneObjectDocument& object = *placed.object;
                const VoxelScene::ParticipationDecision decision = VoxelScene::ResolveParticipation(object);

                if(!decision.participates)
                {
                    continue;
                }

                CheckCancelled();
                std::array<std::byte, sizeof(Matrix4::m)> place;
                std::memcpy(place.data(), &placed.world.m, place.size());

                // The same mesh in the same place is the same geometry.
                if(!m_seen.emplace(object.meshReference, place).second)
                {
                    continue;
                }

                try
                {
                    auto extent = m_extents.find(object.meshReference);

                    if(extent == m_extents.end())
                    {
                        extent = m_extents.emplace(object.meshReference, ExtentOf(*m_meshes.Get(object.meshReference))).first;
                    }

                    if(extent->second.triangles == 0)
                    {
                        continue;
                    }

                    Piece piece{"'" + object.name + "' in " + levelName, object.meshReference, placed.world, decision.orientation,
                        extent->second.triangles};
                    PlaceExtent(extent->second, piece);
                    const auto finite = [](double value) { return std::isfinite(value); };

                    if(!std::ranges::all_of(piece.minimum, finite) || !std::ranges::all_of(piece.maximum, finite))
                    {
                        throw std::runtime_error("It is not at a finite place.");
                    }

                    m_pieces.push_back(std::move(piece));
                }
                catch(const std::exception& exception)
                {
                    m_problems += "\n  '" + object.name + "' in " + levelName + ": " + exception.what();
                }
            }
        }

        // Every region something can reach, with one to spare on each side.
        Part Whole() const
        {
            const double region = std::ldexp(static_cast<double>(m_settings.regionBricks * Voxel::BrickVoxels), m_settings.baseExponent);
            const double reach = std::ldexp(static_cast<double>(Voxel::RegionHaloBricks(m_settings) * Voxel::BrickVoxels + 2),
                m_settings.baseExponent);
            Part whole;

            for(std::size_t axis = 0; axis < 3; ++axis)
            {
                double low = std::numeric_limits<double>::infinity();
                double high = -low;

                for(const Piece& piece : m_pieces)
                {
                    low = (std::min)(low, piece.minimum[axis]);
                    high = (std::max)(high, piece.maximum[axis]);
                }

                low = std::floor((low - reach) / region) - 1.0;
                high = std::floor((high + reach) / region) + 2.0;

                if(low < -static_cast<double>(Voxel::RegionCoordinateLimit) || high > static_cast<double>(Voxel::RegionCoordinateLimit))
                {
                    throw std::runtime_error("The World reaches further than voxels can.");
                }

                whole.first[axis] = static_cast<std::int64_t>(low);
                whole.last[axis] = static_cast<std::int64_t>(high);
            }

            return whole;
        }

        static Voxel::RegionKey Key(const Corner& corner, std::int64_t offset) noexcept
        {
            return {0, static_cast<std::int32_t>(corner[0] + offset), static_cast<std::int32_t>(corner[1] + offset),
                static_cast<std::int32_t>(corner[2] + offset)};
        }

        // The objects that can reach a region of the part, in the World's order.
        std::vector<std::uint32_t> Reaching(const Part& part) const
        {
            Voxel::Point minimum;
            Voxel::Point maximum;
            const Voxel::RegionKey lowest = Key(part.first, 0);
            const Voxel::RegionKey highest = Key(part.last, -1);

            for(std::size_t axis = 0; axis < 3; ++axis)
            {
                minimum[axis] = (std::min)(Voxel::RegionGeometryBounds(lowest, m_settings).minimum[axis],
                    Voxel::RegionClassificationBounds(lowest, m_settings).minimum[axis]);
                maximum[axis] = (std::max)(Voxel::RegionGeometryBounds(highest, m_settings).maximum[axis],
                    Voxel::RegionClassificationBounds(highest, m_settings).maximum[axis]);
            }

            std::vector<std::uint32_t> found;
            m_tree.Query(minimum, maximum, found);
            return found;
        }

        bool Descend(const Part& part, const Visit& visit)
        {
            CheckCancelled();
            const std::vector<std::uint32_t> pieces = Reaching(part);

            if(pieces.empty())
            {
                return true;
            }

            std::size_t triangles = 0;

            for(const std::uint32_t piece : pieces)
            {
                triangles += m_pieces[piece].triangles;
            }

            std::size_t longest = 0;

            for(std::size_t axis = 1; axis < 3; ++axis)
            {
                longest = part.last[axis] - part.first[axis] > part.last[longest] - part.first[longest] ? axis : longest;
            }

            const std::int64_t length = part.last[longest] - part.first[longest];

            if(triangles <= m_partTriangles || length == 1)
            {
                return Show(part, pieces, visit);
            }

            Part lower = part;
            Part upper = part;
            lower.last[longest] = upper.first[longest] = part.first[longest] + length / 2;
            return Descend(lower, visit) && Descend(upper, visit);
        }

        bool Show(const Part& part, std::vector<std::uint32_t> pieces, const Visit& visit)
        {
            Voxel::GeometrySnapshot snapshot = Build(pieces);

            // Which way round a closed shape counts depends on the shapes around it, and those may reach no region of this part. They are
            // judged at a point on the shape, so whatever lies there is needed too.
            std::vector<std::uint32_t> found;
            std::set<std::uint32_t> all(pieces.begin(), pieces.end());

            for(const Voxel::SnapshotPiece& piece : snapshot.GetPieces())
            {
                if(!piece.closed)
                {
                    continue;
                }

                const auto& corners = snapshot.GetTriangles()[piece.firstTriangle].corners;
                Voxel::Point point;

                for(std::size_t axis = 0; axis < 3; ++axis)
                {
                    point[axis] = (corners[0][axis] + corners[1][axis] + corners[2][axis]) / 3.0;
                }

                m_tree.Query(point, point, found);
                all.insert(found.begin(), found.end());
            }

            if(all.size() > pieces.size())
            {
                pieces.assign(all.begin(), all.end());
                snapshot = Build(pieces);
            }

            CheckCancelled();
            const Voxel::BakeAcceleration acceleration(snapshot);
            return visit(snapshot, acceleration, [part](const Voxel::RegionKey& key) { return part.Contains(key); });
        }

        Voxel::GeometrySnapshot Build(const std::vector<std::uint32_t>& pieces)
        {
            std::vector<Voxel::MeshInput> inputs;
            inputs.reserve(pieces.size());

            for(const std::uint32_t index : pieces)
            {
                CheckCancelled();
                const Piece& piece = m_pieces[index];
                auto input = VoxelScene::PlaceMesh(*m_meshes.Get(piece.mesh), piece.world, piece.orientation);

                if(!input)
                {
                    throw std::runtime_error("The voxel geometry of " + piece.name + " cannot be used: it " + input.error() + ".");
                }

                inputs.push_back(std::move(*input));
            }

            auto snapshot = Voxel::GeometrySnapshot::Build(inputs);

            if(!snapshot)
            {
                throw std::runtime_error("Cannot build the voxel geometry snapshot: " + snapshot.error());
            }

            return std::move(*snapshot);
        }

        const Voxel::BakeSettings m_settings;
        const std::size_t m_partTriangles;
        const std::atomic<bool>* m_cancel;
        Meshes m_meshes;
        std::vector<Piece> m_pieces;
        Voxel::BoxTree m_tree;
        std::unordered_map<std::string, MeshExtent> m_extents;
        std::set<std::pair<std::string, std::array<std::byte, sizeof(Matrix4::m)>>> m_seen;
        std::string m_problems;
    };
}

std::expected<Voxel::PreparedWorldBake, Voxel::WorldBakeError> Prepare(const World& world, Voxel::AssetStore& store,
    const Voxel::WorldBakeOptions& options)
{
    try
    {
        Voxel::WorldBakeBuilder builder(store, options);
        std::optional<Voxel::WorldBakeError> failure;
        Walker walker(world, options.settings, options.cancel);

        const bool finished = walker.ForEachPart([&](const Voxel::GeometrySnapshot& snapshot, const Voxel::BakeAcceleration& acceleration,
            const Voxel::RegionFilter& include)
        {
            const auto added = builder.Add(snapshot, acceleration, include);

            if(!added)
            {
                failure = added.error();
            }

            return added.has_value();
        });

        if(!finished)
        {
            return std::unexpected(*failure);
        }

        return builder.Finish();
    }
    catch(const Cancelled&)
    {
        return std::unexpected(Voxel::WorldBakeError{true, "The voxel bake was cancelled; nothing was published."});
    }
    catch(const std::exception& exception)
    {
        return std::unexpected(Voxel::WorldBakeError{false, exception.what()});
    }
}

std::expected<Voxel::WorldPlan, std::string> Plan(const World& world, const Voxel::BakeSettings& settings, std::size_t maximumRegions,
    const std::atomic<bool>* cancel)
{
    try
    {
        Voxel::WorldPlan plan;
        std::string failure;
        Walker walker(world, settings, cancel);

        const bool finished = walker.ForEachPart([&](const Voxel::GeometrySnapshot& snapshot, const Voxel::BakeAcceleration& acceleration,
            const Voxel::RegionFilter& include)
        {
            auto part = Voxel::PlanWorld(snapshot, acceleration, settings, maximumRegions, include);

            if(!part)
            {
                failure = part.error();
                return false;
            }

            const auto merged = Voxel::MergePlans(plan, std::move(*part));

            if(!merged)
            {
                failure = merged.error();
            }

            return merged.has_value();
        });

        if(!finished)
        {
            return std::unexpected(failure);
        }

        return plan;
    }
    catch(const Cancelled&)
    {
        return std::unexpected(std::string("Cancelled."));
    }
    catch(const std::exception& exception)
    {
        return std::unexpected(std::string(exception.what()));
    }
}
}
