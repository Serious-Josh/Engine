#include "Engine/MeshCollisionLibrary.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
    // A stored hull or mesh is never near this; a larger file is not ours.
    constexpr std::uintmax_t MaximumFileBytes = 1024ull * 1024 * 1024;

    struct Surface
    {
        std::vector<Vector3> positions;
        std::vector<Vector3> normals;
        std::span<const std::uint32_t> indices;
    };

    Surface ReadSurface(const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices)
    {
        Surface surface;
        surface.positions.reserve(vertices.size());
        surface.normals.reserve(vertices.size());

        for(const Vertex& vertex : vertices)
        {
            surface.positions.push_back({vertex.position[0], vertex.position[1], vertex.position[2]});
            surface.normals.push_back({vertex.normal[0], vertex.normal[1], vertex.normal[2]});
        }

        surface.indices = indices;
        return surface;
    }

    std::uint64_t HashBytes(std::uint64_t hash, const void* data, std::size_t bytes)
    {
        const auto* source = static_cast<const std::byte*>(data);

        while(bytes > 0)
        {
            const std::size_t count = (std::min)(bytes, sizeof(std::uint64_t));
            std::uint64_t word = 0;
            std::memcpy(&word, source, count);
            hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
            hash ^= hash >> 29;
            source += count;
            bytes -= count;
        }

        return hash;
    }

    std::string FileName(const Surface& surface, Physics::CollisionGeometry::Kind kind)
    {
        std::array<std::uint64_t, 2> hash{0x243F6A8885A308D3ull, 0x13198A2E03707344ull};
        const std::array<std::uint64_t, 4> header{Physics::CollisionGeometry::CookRevision, static_cast<std::uint64_t>(kind),
            surface.positions.size(), surface.indices.size()};

        for(std::uint64_t& part : hash)
        {
            part = HashBytes(part, header.data(), sizeof(header));
            part = HashBytes(part, surface.positions.data(), surface.positions.size() * sizeof(Vector3));

            // A hull depends on the points alone.
            if(kind == Physics::CollisionGeometry::Kind::Triangles)
            {
                part = HashBytes(part, surface.normals.data(), surface.normals.size() * sizeof(Vector3));
                part = HashBytes(part, surface.indices.data(), surface.indices.size_bytes());
            }
        }

        char name[48];
        std::snprintf(name, sizeof(name), "%016llx%016llx.collision", static_cast<unsigned long long>(hash[0]),
            static_cast<unsigned long long>(hash[1]));
        return name;
    }

    std::shared_ptr<const Physics::CollisionGeometry> ReadFile(const std::filesystem::path& path, Physics::CollisionGeometry::Kind kind)
    {
        std::error_code failure;
        const std::uintmax_t bytes = std::filesystem::file_size(path, failure);

        if(failure || bytes == 0 || bytes > MaximumFileBytes)
        {
            return nullptr;
        }

        std::vector<std::byte> payload(static_cast<std::size_t>(bytes));
        std::ifstream file(path, std::ios::binary);

        if(!file.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payload.size())))
        {
            return nullptr;
        }

        std::string error;
        auto loaded = Physics::CollisionGeometry::Load(payload, error);
        return loaded && loaded->GetKind() == kind ? loaded : nullptr;
    }

    // Through a temporary file renamed into place: a crash never leaves a partial one. Without the file the mesh cooks again.
    void WriteFile(const std::filesystem::path& path, const Physics::CollisionGeometry& geometry)
    {
        static std::atomic_uint64_t serial{0};
        std::error_code failure;
        std::filesystem::create_directories(path.parent_path(), failure);
        std::filesystem::path temporary = path;
        temporary += "." + std::to_string(++serial) + ".tmp";
        const std::vector<std::byte> payload = geometry.Payload();
        bool written = false;

        {
            std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
            file.close();
            written = !file.fail();
        }

        if(written)
        {
            std::filesystem::rename(temporary, path, failure);
        }

        if(!written || failure)
        {
            std::filesystem::remove(temporary, failure);
        }
    }
}

MeshCollisionLibrary::~MeshCollisionLibrary()
{
    Clear();
}

void MeshCollisionLibrary::SetCacheDirectory(std::filesystem::path directory)
{
    if(directory != m_cacheDirectory)
    {
        Clear();
        m_cacheDirectory = std::move(directory);
    }
}

std::size_t MeshCollisionLibrary::SelectLevel(const ImportedMesh& mesh, std::int32_t level)
{
    if(level >= 0)
    {
        return (std::min)(static_cast<std::size_t>(level), mesh.coarserLevels.size());
    }

    std::size_t selected = 0;

    // Finer to coarser.
    for(std::size_t index = 0; index < mesh.coarserLevels.size(); ++index)
    {
        if(mesh.coarserLevels[index].error > Physics::PhysicsComponent::AutomaticCollisionError)
        {
            break;
        }

        selected = index + 1;
    }

    return selected;
}

MeshCollisionLibrary::Cooked MeshCollisionLibrary::Prepare(const ImportedMesh& mesh, Physics::ColliderType type, std::int32_t level,
    const std::filesystem::path& cacheDirectory)
{
    using Physics::CollisionGeometry;
    const bool hull = type == Physics::ColliderType::ConvexHull;
    const std::size_t selected = hull ? 0 : SelectLevel(mesh, level);
    const Surface surface = selected == 0 ? ReadSurface(mesh.vertices, mesh.indices) :
        ReadSurface(mesh.coarserLevels[selected - 1].vertices, mesh.coarserLevels[selected - 1].indices);
    const CollisionGeometry::Kind kind = hull ? CollisionGeometry::Kind::Hull : CollisionGeometry::Kind::Triangles;
    const std::filesystem::path path = cacheDirectory.empty() ? std::filesystem::path{} : cacheDirectory / FileName(surface, kind);
    Cooked cooked;

    if(!path.empty())
    {
        cooked.geometry = ReadFile(path, kind);
        cooked.fromCache = cooked.geometry != nullptr;
    }

    if(!cooked.geometry)
    {
        cooked.geometry = hull ? CollisionGeometry::CookHull(surface.positions, cooked.error) :
            CollisionGeometry::CookTriangles(surface.positions, surface.indices, surface.normals, cooked.error);

        if(cooked.geometry && !path.empty())
        {
            WriteFile(path, *cooked.geometry);
        }
    }

    return cooked;
}

MeshCollisionLibrary::Result MeshCollisionLibrary::Request(const std::string& reference, Physics::ColliderType type, std::int32_t level,
    const Source& source)
{
    if(!source || !Physics::UsesCollisionGeometry(type))
    {
        return {State::Failed, nullptr, "The object has no mesh to collide with."};
    }

    Entry& entry = m_entries[{reference, type, type == Physics::ColliderType::Mesh ? level : 0}];

    if(!entry.cooked || (source.mesh && entry.mesh.lock() != source.mesh))
    {
        entry.job.Cancel();
        entry.mesh = source.mesh;
        entry.cooked = std::make_shared<Cooked>();
        // Positions, normals, indices and Box3D's working copies of them.
        const std::uint64_t peakBytes = source.mesh ? source.mesh->vertices.size() * 64ull + source.mesh->indices.size() * 64ull :
            64ull * 1024 * 1024;
        entry.job = JobPool::Pool::Shared().Submit(JobPool::Priority::Load, peakBytes,
            [source, type, level, directory = m_cacheDirectory, cooked = entry.cooked](const JobPool::Context&)
        {
            if(source.stored)
            {
                cooked->geometry = source.stored(type, level);
                cooked->fromCache = cooked->geometry != nullptr;

                if(cooked->geometry)
                {
                    return;
                }
            }

            const auto mesh = source.mesh ? source.mesh : source.read();

            if(!mesh)
            {
                cooked->error = "The mesh could not be read.";
                return;
            }

            *cooked = Prepare(*mesh, type, level, directory);
        });
    }

    if(!entry.job.Finished())
    {
        return {};
    }

    if(entry.job.GetState() != JobPool::State::Succeeded)
    {
        return {State::Failed, nullptr, entry.job.Error()};
    }

    return entry.cooked->geometry ? Result{State::Ready, entry.cooked->geometry, {}} : Result{State::Failed, nullptr, entry.cooked->error};
}

void MeshCollisionLibrary::Trim()
{
    std::erase_if(m_entries, [](const auto& entry)
    {
        const Entry& value = entry.second;
        return value.job.Finished() && (!value.cooked->geometry || value.cooked->geometry.use_count() == 1);
    });
}

void MeshCollisionLibrary::Clear()
{
    for(auto& [key, entry] : m_entries)
    {
        entry.job.Cancel();
    }

    for(auto& [key, entry] : m_entries)
    {
        entry.job.Wait();
    }

    m_entries.clear();
}

MeshCollisionLibrary::Statistics MeshCollisionLibrary::GetStatistics() const
{
    Statistics statistics;
    statistics.meshes = m_entries.size();

    for(const auto& [key, entry] : m_entries)
    {
        if(!entry.job.Finished())
        {
            ++statistics.preparing;
        }
        else if(!entry.cooked->geometry)
        {
            ++statistics.failed;
        }
        else
        {
            ++(entry.cooked->fromCache ? statistics.loaded : statistics.cooked);
            statistics.bytes += entry.cooked->geometry->GetByteCount();
        }
    }

    return statistics;
}
