#pragma once

#include "assets/DecalMaterialAsset.h"
#include "Math/Matrix4.h"
#include "Renderer/Decals/DecalCellHash.h"
#include "Renderer/Decals/DecalGpuTypes.h"
#include "Renderer/MaterialTypes.h"

#include <array>
#include <cstdint>
#include <deque>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// One placed decal as the scene hands it to the renderer (decal phase P0).
struct DecalInstance
{
    // Stable identity across frames (DecalInstanceKey of the owning object's id); also the decal's order key in its cells.
    std::uint64_t key = 0;
    // The owning Local Level's row (0: the World or the Editor's own edits).
    std::uint32_t owner = 0;
    // The entity's presented world matrix: the decal is its unit cube ([-0.5, 0.5]^3), projecting along local -Z.
    Matrix4 world = Matrix4::Identity();
    std::int32_t priority = 0;
    std::uint8_t receiverMask = MaterialDecalGroup::Default;
    float angleFadeStartDegrees = 60.0f;
    float angleFadeEndDegrees = 80.0f;
    float depthFade = 0.1f;
    float opacity = 1.0f;
    // The decal material's row in the decal material table.
    std::uint32_t materialRow = 0;
    DecalBlendMode blendMode = DecalBlendMode::Paint;
    bool visible = true;
    // Phase P2: the decal moves (attached to a moving object, or a runtime decal): listed in the dynamic hash, and a move
    // rewrites its record in place.
    bool dynamic = false;
    // Paint canvases (2026-12-23): a canvas tile (Renderer PaintCanvasTextures), not a placed decal. It takes a slot of the
    // canvas range (DecalLimits::CanvasCapacity), materialRow is its texture's descriptor, and full sets (Apply) leave it alone.
    bool canvas = false;

    bool operator==(const DecalInstance& other) const;
};

class Texture;

// One frame's decal change, from the scene to the renderer (Renderer::SetSceneDecals).
struct DecalFrameInput
{
    enum class Kind : std::uint8_t
    {
        // Nothing changed.
        Unchanged,
        // `decals` is the complete set (sorted by key, unique): the renderer diffs it against what it holds.
        Full,
        // `decals` are added or updated and `removals` removed; everything else stays.
        Patch
    };

    Kind kind = Kind::Unchanged;
    std::vector<DecalInstance> decals;
    std::vector<std::uint64_t> removals;
    // The decal material table when it changed (every row; row = index), the rows that changed, and the textures the rows
    // reference (the renderer makes them shader-readable before the frame reads them).
    bool materialsChanged = false;
    std::vector<GPUDecalMaterial> materials;
    std::vector<std::uint32_t> dirtyMaterialRows;
    std::vector<Texture*> textures;
};

// A stable 64-bit key of an object id (FNV-1a).
std::uint64_t DecalInstanceKey(std::string_view objectID);

// Bounding spheres (x, y, z, radius) merged into at most `maximum` spheres that cover them all: neighbours (median splits along
// the longest extent) share one.
std::vector<std::array<float, 4>> MergeDecalRegions(std::vector<std::array<float, 4>> regions, std::size_t maximum);

// The GPU record of an instance and its box's world corners; false when its matrix cannot be inverted or is not finite.
bool BuildDecalRecord(const DecalInstance& instance, GPUDecalRecord& record, float corners[8][3]);

namespace Accumulation
{
class CanvasStore;
}

// Paint canvases (2026-12-23): the owner every canvas tile decal is listed under (no level's row), so removing a level's placed
// decals never touches them.
inline constexpr std::uint32_t CanvasDecalOwner = 0xFFFFFFF0u;
// A canvas tile as a hidden Accumulation decal: its 1 m x 1 m x 2 cm box on the tile's plane (+Z the plane's normal), every
// receiver group, the texture's descriptor in materialRow. False when the store has no such tile's plane.
bool BuildCanvasDecalInstance(const Accumulation::CanvasStore& store, std::uint64_t tileKey, std::uint32_t textureIndex,
    DecalInstance& instance);

// Decal phase P0: the renderer's resident decal set. It owns the decal table's slots (a fence-gated free list: a freed slot is
// reused only after the GPU finished every frame that could read it) and the world cell hash, and it records which table
// records and hash slots changed, so uploads follow the change. Applying a full set diffs it by key; Patch takes only what
// changed. Every add, change and remove also records the decal's bounding spheres (before and after) for the regional history
// invalidation (Renderer m_restirPtGeometryRegions); decals never reset history.
class DecalScene
{
public:
    struct Changes
    {
        std::uint32_t added = 0;
        std::uint32_t changed = 0;
        std::uint32_t removed = 0;
        // Refused: no free slot, a degenerate matrix, or a box too large or out of range.
        std::uint32_t refused = 0;
    };

    DecalScene();

    // The complete set, sorted by key and unique. Canvas tiles are not part of it (they come and go through Patch).
    Changes Apply(std::span<const DecalInstance> instances);
    // Adds or updates `upserts` and removes `removals` (keys), touching nothing else.
    Changes Patch(std::span<const DecalInstance> upserts, std::span<const std::uint64_t> removals);
    // Removes every decal of an owner (its level unloaded): only the cells it touched are compacted.
    Changes RemoveOwner(std::uint32_t owner);
    // Removes every decal; their slots retire as removed ones do.
    void Clear();

    // Frame boundaries: Collect returns slots whose retiring fence completed to the free list; Retire tags the slots freed since
    // the last call with the fence of the submission that last could read them.
    void Collect(std::uint64_t completedFence);
    void Retire(std::uint64_t fence);
    // After a GPU drain: every retired slot is free.
    void CollectAll();

    bool HasDecals() const
    {
        return !m_resident.empty();
    }

    std::uint32_t Count() const
    {
        return static_cast<std::uint32_t>(m_resident.size());
    }

    // Paint canvases: the resident canvas tiles (counted in Count; the Editor's decal counters leave them out).
    std::uint32_t CanvasCount() const
    {
        return m_canvasCount;
    }

    std::uint32_t FreeCanvasSlotCount() const
    {
        return static_cast<std::uint32_t>(m_freeCanvasSlots.size());
    }

    // MaterialDecalGroup bits some visible decal receives on (the union of their receiver masks).
    std::uint32_t ReceiverGroups() const;

    // Phase P2: visible decals using a decal material row, and a counter that moves whenever any row's count does (the
    // resolve pass then rechecks which optional channels the visible decals use).
    std::uint32_t VisibleCountOfRow(std::uint32_t row) const
    {
        return row < m_rowCounts.size() ? m_rowCounts[row] : 0u;
    }

    std::uint64_t VisibleVersion() const
    {
        return m_visibleVersion;
    }

    // p5-emissive-lights: the slots of the visible decals using a material row (empty: none), the resident instance in a slot
    // (null for a free one), and a counter that moves whenever a visible decal is added, removed, moved or restyled (decal
    // light selection reruns then).
    const std::unordered_set<std::uint32_t>& VisibleSlotsOfRow(std::uint32_t row) const;
    const DecalInstance* InstanceInSlot(std::uint32_t slot) const;

    std::uint64_t LightInputVersion() const
    {
        return m_lightInputVersion;
    }

    // The decal material table changed: decals whose material started or stopped glowing are re-marked in their cells
    // (GpuDecalCellFlags::Emits). The resident decals are scanned only when some row's emission changed (an edit).
    void SetMaterials(std::span<const GPUDecalMaterial> materials);

    // p5-emissive-lights: the slots that are this frame's decal lights. Each slot that joins or leaves has its record's Light
    // flag (GpuDecalFlags::Light) changed and uploaded with the frame's other changed records.
    void SetLightSlots(std::span<const std::uint32_t> slots);

    std::uint32_t FreeSlotCount() const
    {
        return static_cast<std::uint32_t>(m_freeSlots.size());
    }

    std::uint32_t RetiredSlotCount() const;

    // The table slot of a key, or UINT32_MAX.
    std::uint32_t SlotOf(std::uint64_t key) const;

    std::span<const GPUDecalRecord> Records() const
    {
        return m_records;
    }

    // Table records changed since the last call (sorted, unique).
    void TakeDirtyRecords(std::vector<std::uint32_t>& records);
    // Bounding spheres (x, y, z, radius) of every decal changed since the last call, before and after.
    void TakeChangedRegions(std::vector<std::array<float, 4>>& regions);

    DecalCellHash& Cells()
    {
        return m_cells;
    }

    const DecalCellHash& Cells() const
    {
        return m_cells;
    }

    // Phase P2: the hash of dynamic decals (DecalInstance::dynamic), and how many visible ones it lists.
    DecalCellHash& DynamicCells()
    {
        return m_dynamicCells;
    }

    const DecalCellHash& DynamicCells() const
    {
        return m_dynamicCells;
    }

    std::uint32_t DynamicCount() const
    {
        return m_dynamicCount;
    }

private:
    struct Resident
    {
        std::uint32_t slot = 0;
        DecalInstance instance;
        std::vector<std::uint64_t> cells;
        std::array<float, 4> sphere = {};
    };

    bool Add(const DecalInstance& instance);
    void Erase(std::unordered_map<std::uint64_t, Resident>::iterator resident);
    // Phase P2: a dynamic decal that only moved keeps its slot: its record is rewritten and its dynamic-hash cells re-listed.
    // False (nothing changed) when the new box is refused.
    bool Move(Resident& resident, const DecalInstance& instance);
    // Phase P3: a decal whose visibility or opacity alone changed (its level revealed or hidden, a runtime decal fading) keeps
    // its slot and its cells: its record is rewritten in place.
    void Restyle(Resident& resident, const DecalInstance& instance);
    DecalCellHash& HashOf(const DecalInstance& instance)
    {
        return instance.dynamic ? m_dynamicCells : m_cells;
    }
    // After a dynamic decal left: an empty dynamic hash starts over, so its longest probe shrinks again.
    void ResetEmptyDynamicHash();
    bool AllocateSlot(std::uint32_t& slot, bool canvas);
    void FreeSlot(std::uint32_t slot);
    void MarkRecord(std::uint32_t slot);
    void ForgetOwnerKey(std::uint32_t owner, std::uint64_t key);
    // Counts a visible decal in or out: its receiver groups (ReceiverGroups), its material row (VisibleCountOfRow) and the
    // row's slots (VisibleSlotsOfRow).
    void CountVisible(const DecalInstance& instance, std::uint32_t slot, int direction);
    // The record's Light flag as the slot's light state says (Add and Move rebuild records from their instance).
    void ApplyLightFlag(std::uint32_t slot);
    // The decal glows: its material row emits and it is not an accumulation decal (which never draws emission).
    bool Emits(const DecalInstance& instance) const;

    std::unordered_map<std::uint64_t, Resident> m_resident;
    std::unordered_map<std::uint32_t, std::unordered_set<std::uint64_t>> m_ownerKeys;
    std::vector<GPUDecalRecord> m_records;
    DecalCellHash m_cells;
    DecalCellHash m_dynamicCells{DecalLimits::DynamicHashSlotCount};
    std::uint32_t m_dynamicCount = 0;

    // Free slots, highest first, so the lowest is taken next (records stay packed at the front).
    std::vector<std::uint32_t> m_freeSlots;
    // Paint canvases: the canvas range's free slots (highest first) and the resident canvas tiles.
    std::vector<std::uint32_t> m_freeCanvasSlots;
    std::uint32_t m_canvasCount = 0;
    std::vector<std::uint32_t> m_pendingRetire;
    std::deque<std::pair<std::uint64_t, std::vector<std::uint32_t>>> m_retired;

    std::vector<std::uint32_t> m_dirtyRecords;
    std::vector<bool> m_dirtyRecordFlags;
    std::vector<std::array<float, 4>> m_changedRegions;
    // Visible decals per receiver group bit, and per decal material row.
    std::array<std::uint32_t, 8> m_receiverCounts = {};
    std::vector<std::uint32_t> m_rowCounts;
    std::uint64_t m_visibleVersion = 0;
    // p5-emissive-lights: visible slots per material row, the key in each slot (0: free), the decal light slots.
    std::unordered_map<std::uint32_t, std::unordered_set<std::uint32_t>> m_visibleRowSlots;
    std::vector<std::uint64_t> m_slotKeys;
    std::vector<bool> m_lightSlotFlags;
    std::vector<std::uint32_t> m_lightSlots;
    std::uint64_t m_lightInputVersion = 0;
    // Decal material rows whose material has emission (SetMaterials).
    std::vector<bool> m_emissiveRows;
};
