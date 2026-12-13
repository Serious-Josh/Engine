#pragma once

// Threads (design 5.1): presents every Thread Set's generated cells. Each 32 m cell of a set is one catalog-owned generated mesh
// (FileSceneAssetCatalog::RegisterGeneratedMesh) drawn by its own runtime render slot, so it has its own BLAS and TLAS instance
// and is drawn, shadowed and ray traced like any mesh. The slots belong to runtime entities (never saved, never shown in the
// Editor) that follow their Thread Set object's presented world. A set regenerates when its component changes; a cell whose
// geometry is unchanged keeps its slot and mesh. The Engine calls Advance once per frame, before the spawn residency that
// draws the slots.
//
// H2 (load hitches): a set's geometry is generated on a worker (threads, tubes, cells, and each cell mesh's hash, silhouette
// edges and wind trunk: FileSceneAssetCatalog::PrepareGeneratedMesh). Advance adopts it on the main thread once it is done:
// the cell meshes are created and uploaded a few per frame (RegisterPreparedGeneratedMesh), then the cells are swapped in at
// once. Until then the set keeps drawing the cells it had. The meshes are exactly the ones a synchronous generation makes.

#include "Ecs/Entity.h"
#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/Geometry/ThreadMeshGenerator.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/ThreadSetComponent.h"

#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <utility>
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

    ThreadCellPresenter() = default;
    ThreadCellPresenter(const ThreadCellPresenter&) = delete;
    ThreadCellPresenter& operator=(const ThreadCellPresenter&) = delete;
    // Waits for generation workers still running.
    ~ThreadCellPresenter();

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

    // H2: one cell as its generation planned it: what its runtime entity and slot are made from.
    struct PlannedCell
    {
        Threads::CellKey key{};
        // Empty until its mesh is registered (or when it could not be).
        std::string reference;
        std::uint32_t triangles = 0;
        std::uint32_t threads = 0;
        std::vector<std::pair<std::string, std::string>> materialSlotBindings;
    };

    // H2: a set's generation, made on a worker from a copy of its component.
    struct Generation
    {
        ThreadSetComponent component;
        std::vector<PlannedCell> cells;
        // Cell meshes not yet registered, parallel to `cells` (moved out as they are registered).
        std::vector<FileSceneAssetCatalog::PreparedGeneratedMesh> meshes;
        std::size_t registered = 0;
        // Logged on the main thread when the generation is adopted.
        std::string notDrawn;
        std::string unsettled;
        double milliseconds = 0.0;
    };

    struct Set
    {
        Ecs::Entity owner{};
        // The component the cells were made from (valid once `generated`).
        ThreadSetComponent component;
        bool generated = false;
        // The owner's presented world the cells were last posed at.
        Matrix4 world;
        bool posed = false;
        // The scale the cells' slots were taken with (a pose carries no scale).
        Vector3 scale{1.0f, 1.0f, 1.0f};
        std::vector<Cell> cells;
        // Regeneration was refused (no free slot could be made now, a residency transaction pending): retried next frame.
        bool retry = false;
        // H2: the generation the cells were made from (kept so a retry needs no new generation); its meshes are registered.
        std::shared_ptr<const Generation> applied;
        // H2: the generation being made on a worker, and the one whose meshes are being registered.
        std::shared_ptr<std::future<std::shared_ptr<Generation>>> job;
        ThreadSetComponent jobComponent;
        std::shared_ptr<Generation> adopting;
    };

    // H2: starts `set`'s generation for `component` on a worker; a generation it replaces is dropped (its worker finishes
    // unobserved).
    void StartGeneration(FileSceneAssetCatalog& catalog, Set& set, const ThreadSetComponent& component);
    void AbandonGeneration(Set& set);
    // Registers the adopted generation's cell meshes within this frame's budget; true once all are registered.
    bool RegisterGenerationMeshes(FileSceneAssetCatalog& catalog, Generation& generation, double& budgetMs);
    // Swaps `generation`'s cells in for the set's (a cell with the same key and mesh keeps its slot). False when no free slot
    // could be made now: retried next frame.
    bool ApplyGeneration(FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, Renderer& renderer, Set& set,
        const Generation& generation);
    // Drops finished abandoned workers; with `wait`, waits for all of them.
    void CollectAbandoned(bool wait) noexcept;
    void ReleaseCell(FileSceneRuntime& runtime, Renderer& renderer, const Cell& cell) noexcept;
    // False when the owner's scale changed: the cells need new slots.
    bool PoseCells(FileSceneRuntime& runtime, Set& set, const Matrix4& world);

    std::uint64_t m_runtimeIdentity = 0;
    std::uint64_t m_shadowGeneration = 0;
    std::uint64_t m_nextGuid = 1;
    std::vector<Set> m_sets;
    Statistics m_statistics;
    // H2: workers of dropped generations (a future from std::async waits in its destructor, so they are let finish here).
    std::vector<std::shared_ptr<std::future<std::shared_ptr<Generation>>>> m_abandoned;
};
