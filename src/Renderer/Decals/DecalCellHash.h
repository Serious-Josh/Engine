#pragma once

#include "Renderer/Decals/DecalGpuTypes.h"

#include <cstdint>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Decal phase P0 (decision DC1, design §7.1 and §16.2.3): the 3D world cell hash that every renderer path finds decals through.
//
// World space is cut into 1 m cells (cell = floor(p), independent of the camera). Every decal is listed in each cell its box
// overlaps, so a point only ever looks at its own cell. A cell holds at most 32 decals, sorted by priority (highest first) and
// then by the decal's order key; past 32 the lowest are dropped and counted.
//
// The hash is authoritative on the CPU and mirrored to the GPU slot for slot: open addressing with linear probing over a
// fixed slot array, the same hash function in DecalShared.hlsli. Inserting or removing a decal touches only that decal's cells,
// and only the slots that changed are marked for upload, so the cost follows the change, never the number of decals. Each
// cell keeps every decal that overlaps it (also the dropped ones), so removing a decal lets a dropped one back in exactly.
//
// Owners (a Local Level, or the Editor's edit set) keep the cells their decals touched, so removing an owner's decals compacts
// only those cells.
class DecalCellHash
{
public:
    struct Statistics
    {
        // Cells in the hash, and the longest probe any insert needed (a lookup never needs more; it never shrinks).
        std::uint32_t occupiedCells = 0;
        std::uint32_t maximumProbe = 0;
        // Decal entries beyond 32 in their cell (not drawn there), and cells holding 24 or more.
        std::uint32_t droppedEntries = 0;
        std::uint32_t crowdedCells = 0;
        // Inserts refused because the hash was full.
        std::uint32_t refusedCells = 0;
    };

    // DecalLimits::HashSlotCount slots (the world hash), or slotCount (a power of two; phase P2's dynamic hash).
    DecalCellHash();
    explicit DecalCellHash(std::uint32_t slotCount);

    // The cell key of an integer cell coordinate; false outside the packable range.
    static bool PackKey(std::int32_t x, std::int32_t y, std::int32_t z, std::uint64_t& key);
    static void UnpackKey(std::uint64_t key, std::int32_t& x, std::int32_t& y, std::int32_t& z);
    // The slot a key starts probing at in the world hash (DecalShared.hlsli DecalCellHashOf); a smaller hash takes its low bits.
    static std::uint32_t HashOf(std::uint64_t key);

    std::uint32_t SlotCount() const
    {
        return m_slotMask + 1u;
    }

    bool Empty() const
    {
        return m_cells.empty();
    }

    // The cells a box overlaps: corners are its 8 world corners; false when the box is not finite, out of range or larger than
    // MaximumCellsPerDecal. A small margin keeps a surface lying on a cell boundary in both cells.
    static bool CellsOfBox(const float corners[8][3], std::vector<std::uint64_t>& cells);

    // Lists decal `index` (a table slot) in `cells`, owned by `owner`. orderKey breaks priority ties (lower first). Cells that
    // cannot be added (the hash is full) are counted in Statistics::refusedCells. `emits`: the decal glows (an emissive
    // material, not an accumulation decal); a cell listing such a decal has GpuDecalCellFlags::Emits set.
    void Insert(std::uint32_t index, std::int32_t priority, std::uint64_t orderKey, std::uint32_t owner,
        std::span<const std::uint64_t> cells, bool emits = false);
    // Changes whether decal `index`, listed in `cells`, glows (its material's emission was turned on or off).
    void SetEmits(std::uint32_t index, std::span<const std::uint64_t> cells, bool emits);
    // Removes decal `index` from `cells` (those Insert listed it in).
    void Remove(std::uint32_t index, std::uint32_t owner, std::span<const std::uint64_t> cells);
    // Removes every decal of `owner` from the cells it touched; returns the indices removed (each once, sorted).
    std::vector<std::uint32_t> RemoveOwner(std::uint32_t owner);

    // The cells an owner's decals are listed in.
    std::vector<std::uint64_t> OwnerCells(std::uint32_t owner) const;

    // The GPU mirror: every slot, and the slots changed since the last TakeDirtySlots (sorted, unique).
    std::span<const GPUDecalCell> Slots() const
    {
        return m_slots;
    }

    void TakeDirtySlots(std::vector<std::uint32_t>& slots);

    // The decal indices listed in a cell, as the GPU sees them (at most 32, in order); empty for a cell not in the hash.
    std::vector<std::uint32_t> Lookup(std::uint64_t key) const;
    // Every decal overlapping a cell, also those dropped past 32.
    std::uint32_t EntryCount(std::uint64_t key) const;

    const Statistics& GetStatistics() const
    {
        return m_statistics;
    }

    // Drops everything (all slots become dirty).
    void Clear();

private:
    struct Entry
    {
        std::uint32_t index = 0;
        std::int32_t priority = 0;
        std::uint64_t orderKey = 0;
        std::uint32_t owner = 0;
        bool emits = false;
    };

    struct Cell
    {
        std::uint32_t slot = 0;
        // Sorted: priority descending, then order key ascending.
        std::vector<Entry> entries;
    };

    static bool Before(const Entry& left, const Entry& right);

    // The slot holding `key`, or the first empty slot of its probe sequence; false when the hash is full.
    bool FindSlot(std::uint64_t key, std::uint32_t& slot) const;
    // Writes a cell's first 32 entries into its slot.
    void WriteSlot(const Cell& cell, std::uint64_t key);
    // Empties a slot and moves later entries of its probe run back (linear-probing deletion without tombstones).
    void EraseSlot(std::uint32_t slot);
    void MarkDirty(std::uint32_t slot);
    void UpdateCellStatistics(const Cell& cell, std::int32_t sign);

    std::uint32_t m_slotMask = DecalLimits::HashSlotCount - 1u;
    std::vector<GPUDecalCell> m_slots;
    std::vector<std::uint64_t> m_slotKeys;
    std::unordered_map<std::uint64_t, Cell> m_cells;
    std::unordered_map<std::uint32_t, std::unordered_map<std::uint64_t, std::uint32_t>> m_ownerCells;
    std::vector<std::uint32_t> m_dirtySlots;
    std::vector<bool> m_dirtyFlags;
    Statistics m_statistics;
};
