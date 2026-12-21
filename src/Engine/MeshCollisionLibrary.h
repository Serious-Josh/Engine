#pragma once

#include "Core/JobPool.h"
#include "Physics/CollisionGeometry.h"
#include "Physics/PhysicsComponent.h"
#include "assets/ImportedMesh.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <tuple>

// The cooked collision data of the meshes in use: one Physics::CollisionGeometry per mesh, collider type and level of detail, made
// on the JobPool and shared by every body. With a cache directory (Cache/Collision in a project) each result is stored under a hash of
// the triangles it was made from, so a mesh cooks once and then only loads; a changed mesh never finds an old file. The folder is
// disposable. Owner thread only.
class MeshCollisionLibrary
{
public:
    enum class State
    {
        Preparing,
        Ready,
        Failed
    };

    struct Result
    {
        State state = State::Preparing;
        std::shared_ptr<const Physics::CollisionGeometry> geometry;
        // Failed: why the mesh cannot collide.
        std::string error;
    };

    // A mesh in memory, or one the job reads (a mesh the archive holds). Neither: not there yet.
    struct Source
    {
        std::shared_ptr<const ImportedMesh> mesh;
        std::function<std::shared_ptr<const ImportedMesh>()> read;
        // Optional, asked first and on the job: the data as Build Game stored it; null when there is none.
        std::function<std::shared_ptr<const Physics::CollisionGeometry>(Physics::ColliderType, std::int32_t)> stored;

        explicit operator bool() const noexcept
        {
            return mesh || read;
        }
    };

    struct Statistics
    {
        std::size_t meshes = 0;
        std::size_t preparing = 0;
        std::size_t failed = 0;
        std::size_t cooked = 0;
        std::size_t loaded = 0;
        std::size_t bytes = 0;
    };

    // Waits for the running jobs.
    ~MeshCollisionLibrary();

    // Empty: nothing is stored. Forgets every result when it changes.
    void SetCacheDirectory(std::filesystem::path directory);
    // The data of `mesh` under `reference`; the first request starts the job, later ones return its state. Another mesh under the same
    // reference (a reimport) starts over. `level` is PhysicsComponent::collisionLevel and matters to Mesh colliders only.
    Result Request(const std::string& reference, Physics::ColliderType type, std::int32_t level, const Source& source);
    // Drops the failures and the results only the library holds (bodies keep theirs); they load again from the cache.
    void Trim();
    void Clear();
    Statistics GetStatistics() const;

    // The level of `mesh` a Mesh collider uses for an authored collision level.
    static std::size_t SelectLevel(const ImportedMesh& mesh, std::int32_t level);

    struct Cooked
    {
        std::shared_ptr<const Physics::CollisionGeometry> geometry;
        std::string error;
        bool fromCache = false;
    };
    // What a job does. Any thread.
    static Cooked Prepare(const ImportedMesh& mesh, Physics::ColliderType type, std::int32_t level,
        const std::filesystem::path& cacheDirectory);

private:
    using Key = std::tuple<std::string, Physics::ColliderType, std::int32_t>;

    struct Entry
    {
        // Unset for a mesh the job read.
        std::weak_ptr<const ImportedMesh> mesh;
        JobPool::Handle job;
        // Written by the job, read once it finished.
        std::shared_ptr<Cooked> cooked;
    };

    std::filesystem::path m_cacheDirectory;
    std::map<Key, Entry> m_entries;
};
