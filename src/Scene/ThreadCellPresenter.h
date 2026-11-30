#pragma once

// Threads (design 5.1): presents every Thread Set's generated cells. Each 32 m cell of a set is one catalog-owned generated mesh
// (FileSceneAssetCatalog::RegisterGeneratedMesh) drawn by its own runtime render slot, so it has its own BLAS and TLAS instance
// and is drawn, shadowed and ray traced like any mesh. The slots belong to runtime entities (never saved, never shown in the
// Editor) that follow their Thread Set object's presented world. A set regenerates when its component changes; a cell whose
// geometry is unchanged keeps its slot and mesh. The Engine calls Advance once per frame, before the spawn residency that
// draws the slots.

#include "Ecs/Entity.h"
#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/Geometry/ThreadMeshGenerator.h"
#include "Scene/ThreadSetComponent.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

class FileSceneAssetCatalog;
class FileSceneRuntime;
class Renderer;

class ThreadCellPresenter
{
    public:
    struct Statistics
    {
        std::size_t sets = 0;
        std::size_t cells = 0;
        std::size_t threads = 0;
        std::size_t triangles = 0;
        // The last regeneration's CPU time (generation, cells and mesh registration).
        double lastGenerationMs = 0.0;
    };

    // `mayRestructure`: no residency, membership or scene operation is pending, so cells may be made and released now
    // (otherwise they only follow their owners, and changes wait).
    void Advance(FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, Renderer& renderer, bool mayRestructure);

    // Forgets every set and releases their slots when `runtime` is still the scene they were made for (null: the scene is gone,
    // nothing to release).
    void Reset(FileSceneRuntime* runtime, Renderer* renderer) noexcept;

    // The Thread Set object whose cell a render slot presents (viewport picking selects the set).
    std::optional<Ecs::Entity> OwnerOfSlot(std::size_t slot) const noexcept;
    // The render slot of that Thread Set object (what viewport picking selects), when `runtime` is the scene the cells were
    // made for.
    std::optional<std::size_t> OwnerRenderSlot(const FileSceneRuntime& runtime, std::size_t slot) const noexcept;

    const Statistics& GetStatistics() const noexcept
    {
        return m_statistics;
    }

    private:
    struct Cell
    {
        Threads::CellKey key{};
        std::string reference;
        Ecs::Entity entity{};
        std::size_t slot = 0;
        std::uint32_t triangles = 0;
        std::uint32_t threads = 0;
    };

    struct Set
    {
        Ecs::Entity owner{};
        ThreadSetComponent component;
        // The owner's presented world the cells were last posed at.
        Matrix4 world;
        bool posed = false;
        // The scale the cells' slots were taken with (a pose carries no scale).
        Vector3 scale{1.0f, 1.0f, 1.0f};
        std::vector<Cell> cells;
        // Regeneration was refused (no free slot could be made now, a residency transaction pending): retried next frame.
        bool retry = false;
    };

    bool Regenerate(FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, Renderer& renderer, Set& set,
        const ThreadSetComponent& component);
    void ReleaseCell(FileSceneRuntime& runtime, Renderer& renderer, const Cell& cell) noexcept;
    // False when the owner's scale changed: the cells need new slots.
    bool PoseCells(FileSceneRuntime& runtime, Set& set, const Matrix4& world);

    std::uint64_t m_runtimeIdentity = 0;
    std::uint64_t m_shadowGeneration = 0;
    std::uint64_t m_nextGuid = 1;
    std::vector<Set> m_sets;
    Statistics m_statistics;
};
