#pragma once

// UV tiling per mesh and object (decisions U1-U3, Josh 2026-12-24; per-object mesh copies, coordinator decision 19:55Z): keeps
// every authored object drawing the mesh its effective UV transform asks for. An object whose effective transform is the
// identity draws its authored (shared) mesh; any other draws a derived copy with the transform baked into its texture
// coordinates, levels of detail included (FileSceneAssetCatalog::RegisterDerivedMesh, SurfaceUV::Bake). Objects with the same
// mesh and the same effective transform share one copy; copies no object uses are released (AdvanceDerivedMeshes).
//
// The effective transform of a material slot: the object's Inspector override (SurfaceUVComponent), else the mesh's slot
// default (AssetRecord::defaultUVTransforms), else the slot material's legacy tiling, which the material itself still applies
// (so the copy bakes SurfaceUV::Relative(effective, legacy)). An engine primitive (Cube, Sphere) with "UVs follow object size"
// also bakes its real size (its presented world scale over the texture size).
//
// Swap when ready: a resident object keeps drawing its current mesh while its copy is made; the swap is one mesh residency
// publication (FileSceneRuntime::PrepareMeshResidencyBatch accepts a resident object whose current and arriving meshes are
// the authored mesh or copies of it), so the object never disappears and ray tracing follows in the same publication. A
// pending object first becomes resident with its authored mesh as before. A changed transform waits until it has been steady
// for a moment (a gizmo drag of a primitive's scale makes one copy when the drag stops, not one per frame).
//
// The Engine calls Advance once per frame before Render, outside recording. Editor and Play only: an archive catalog has no
// copies (Build Game bakes them into cooked meshes).

#include "Ecs/Entity.h"
#include "Scene/FileSceneRuntime.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class FileSceneAssetCatalog;
class ProjectAssetRegistry;
class Renderer;

class SurfaceUVPresenter
{
    public:
    struct Statistics
    {
        // Authored objects drawing a derived copy, the copies the catalog holds, and the swaps waiting for a publication.
        std::size_t objectsWithCopies = 0;
        std::size_t copies = 0;
        std::size_t swapsWaiting = 0;
        // Objects whose copy or swap is still to come (settling after an edit, baking, or waiting for a publication).
        std::size_t objectsWaiting = 0;
        // The last copy's CPU bake and upload time.
        double lastCopyMs = 0.0;
    };

    // `mayStage`: nothing else uses the residency publication slot and no scene operation is pending, so swaps may be returned
    // (the caller stages them as one batch) and unused copies released. At most `batchLimit` swaps.
    std::vector<FileSceneRuntime::MeshResidencyRequest> Advance(FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog,
        const ProjectAssetRegistry* registry, Renderer& renderer, bool mayStage, std::size_t batchLimit);

    // A staged batch was refused for `objectID` (empty: the whole batch): it counts an attempt for that object.
    void NoteRefused(std::string_view objectID);

    void Reset() noexcept;
    const Statistics& GetStatistics() const noexcept
    {
        return m_statistics;
    }

    // How long a changed transform must stay unchanged before its copy is made.
    static constexpr std::chrono::milliseconds SettleTime{200};
    // Staged swaps of one wanted mesh that did not land before the object is left as it is (until its transform changes).
    static constexpr int MaximumAttempts = 3;
    // Main-thread time per frame for baking and uploading copies (at least one copy a frame).
    static constexpr double CopyBudgetMs = 4.0;

    private:
    struct ObjectState
    {
        // The bake key the object wants ("" : its authored mesh) and the derived reference for it.
        std::string bakeKey;
        std::string wantedReference;
        std::string baseReference;
        std::chrono::steady_clock::time_point changed{};
        int attempts = 0;
        bool failed = false;
        bool primitiveFollower = false;
        bool seen = false;
    };

    std::unordered_map<std::string, ObjectState> m_objects;
    std::uint64_t m_runtimeIdentity = 0;
    std::uint64_t m_shadowGeneration = 0;
    Statistics m_statistics;
    // The objects the last returned batch named (an attempt each when NoteRefused names none of them).
    std::vector<std::string> m_lastBatch;
    // The copies objects want (kept from release).
    std::set<std::string, std::less<>> m_keep;

    // What the last scan read; while it holds, nothing waits and no primitive follows its size, a frame skips the scan.
    struct ScanStamp
    {
        FileSceneRuntime::AuthoredStamp authored;
        std::uint64_t bindingSequence = 0;
        std::uint64_t residencyRevision = 0;
        std::uint64_t registryRevision = 0;

        bool operator==(const ScanStamp&) const = default;
    };
    ScanStamp m_lastScan;
    bool m_waiting = false;
    bool m_followers = false;
};
