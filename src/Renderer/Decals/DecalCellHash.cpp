#include "Renderer/Decals/DecalCellHash.h"

#include <algorithm>
#include <cmath>

namespace
{
    constexpr std::uint64_t EmptyKey = 0xFFFFFFFFFFFFFFFFull;
    constexpr std::uint32_t WorldSlotMask = DecalLimits::HashSlotCount - 1u;
    constexpr std::uint64_t CoordinateMask = (1ull << 21u) - 1ull;
    // Keeps a surface lying exactly on a cell boundary in both cells (millimetres; far below a decal's size).
    constexpr double CellMargin = 0.002;

    std::uint32_t Mix(std::uint32_t value)
    {
        value ^= value >> 16u;
        value *= 0x7FEB352Du;
        value ^= value >> 15u;
        value *= 0x846CA68Bu;
        value ^= value >> 16u;
        return value;
    }
}

DecalCellHash::DecalCellHash()
{
    Clear();
}

DecalCellHash::DecalCellHash(std::uint32_t slotCount)
    : m_slotMask(slotCount - 1u)
{
    Clear();
}

bool DecalCellHash::PackKey(std::int32_t x, std::int32_t y, std::int32_t z, std::uint64_t& key)
{
    const std::int64_t bias = DecalLimits::CellCoordinateBias;
    const std::int64_t limit = 2 * bias;
    const std::int64_t biased[3] = {std::int64_t(x) + bias, std::int64_t(y) + bias, std::int64_t(z) + bias};

    for(const std::int64_t coordinate : biased)
    {
        if(coordinate < 0 || coordinate >= limit)
        {
            return false;
        }
    }

    key = std::uint64_t(biased[0]) | (std::uint64_t(biased[1]) << 21u) | (std::uint64_t(biased[2]) << 42u);
    return true;
}

void DecalCellHash::UnpackKey(std::uint64_t key, std::int32_t& x, std::int32_t& y, std::int32_t& z)
{
    x = static_cast<std::int32_t>(key & CoordinateMask) - DecalLimits::CellCoordinateBias;
    y = static_cast<std::int32_t>((key >> 21u) & CoordinateMask) - DecalLimits::CellCoordinateBias;
    z = static_cast<std::int32_t>((key >> 42u) & CoordinateMask) - DecalLimits::CellCoordinateBias;
}

std::uint32_t DecalCellHash::HashOf(std::uint64_t key)
{
    const std::uint32_t low = static_cast<std::uint32_t>(key);
    const std::uint32_t high = static_cast<std::uint32_t>(key >> 32u);
    return Mix(low * 0x9E3779B1u ^ Mix(high + 0x7F4A7C15u)) & WorldSlotMask;
}

bool DecalCellHash::CellsOfBox(const float corners[8][3], std::vector<std::uint64_t>& cells)
{
    cells.clear();
    double minimum[3] = {corners[0][0], corners[0][1], corners[0][2]};
    double maximum[3] = {minimum[0], minimum[1], minimum[2]};

    for(int corner = 0; corner < 8; ++corner)
    {
        for(int axis = 0; axis < 3; ++axis)
        {
            const double value = corners[corner][axis];

            if(!std::isfinite(value))
            {
                return false;
            }

            minimum[axis] = (std::min)(minimum[axis], value);
            maximum[axis] = (std::max)(maximum[axis], value);
        }
    }

    std::int64_t first[3] = {};
    std::int64_t last[3] = {};
    std::uint64_t count = 1;

    for(int axis = 0; axis < 3; ++axis)
    {
        first[axis] = static_cast<std::int64_t>(std::floor((minimum[axis] - CellMargin) / DecalLimits::CellSize));
        last[axis] = static_cast<std::int64_t>(std::floor((maximum[axis] + CellMargin) / DecalLimits::CellSize));
        count *= static_cast<std::uint64_t>(last[axis] - first[axis] + 1);

        if(count > DecalLimits::MaximumCellsPerDecal)
        {
            return false;
        }
    }

    cells.reserve(static_cast<std::size_t>(count));

    for(std::int64_t z = first[2]; z <= last[2]; ++z)
    {
        for(std::int64_t y = first[1]; y <= last[1]; ++y)
        {
            for(std::int64_t x = first[0]; x <= last[0]; ++x)
            {
                std::uint64_t key = 0;

                if(!PackKey(static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), static_cast<std::int32_t>(z), key))
                {
                    cells.clear();
                    return false;
                }

                cells.push_back(key);
            }
        }
    }

    return true;
}

bool DecalCellHash::Before(const Entry& left, const Entry& right)
{
    if(left.priority != right.priority)
    {
        return left.priority > right.priority;
    }

    if(left.orderKey != right.orderKey)
    {
        return left.orderKey < right.orderKey;
    }

    return left.index < right.index;
}

bool DecalCellHash::FindSlot(std::uint64_t key, std::uint32_t& slot) const
{
    std::uint32_t probe = HashOf(key) & m_slotMask;

    for(std::uint32_t step = 0; step <= m_slotMask; ++step)
    {
        const std::uint64_t stored = m_slotKeys[probe];

        if(stored == key || stored == EmptyKey)
        {
            slot = probe;
            return true;
        }

        probe = (probe + 1u) & m_slotMask;
    }

    return false;
}

void DecalCellHash::MarkDirty(std::uint32_t slot)
{
    if(!m_dirtyFlags[slot])
    {
        m_dirtyFlags[slot] = true;
        m_dirtySlots.push_back(slot);
    }
}

void DecalCellHash::WriteSlot(const Cell& cell, std::uint64_t key)
{
    GPUDecalCell& gpu = m_slots[cell.slot];
    gpu = GPUDecalCell{};
    gpu.keyLow = static_cast<std::uint32_t>(key);
    gpu.keyHigh = static_cast<std::uint32_t>(key >> 32u);
    gpu.count = static_cast<std::uint32_t>((std::min<std::size_t>)(cell.entries.size(), DecalLimits::DecalsPerCell));

    for(std::uint32_t entry = 0; entry < gpu.count; ++entry)
    {
        const std::uint32_t index = cell.entries[entry].index & 0xFFFFu;
        gpu.indices[entry / 2u] |= index << ((entry & 1u) * 16u);

        if(cell.entries[entry].emits)
        {
            gpu.flags |= GpuDecalCellFlags::Emits;
        }
    }

    m_slotKeys[cell.slot] = key;
    MarkDirty(cell.slot);
}

void DecalCellHash::UpdateCellStatistics(const Cell& cell, std::int32_t sign)
{
    const std::size_t entries = cell.entries.size();
    const std::uint32_t dropped = entries > DecalLimits::DecalsPerCell ?
        static_cast<std::uint32_t>(entries - DecalLimits::DecalsPerCell) : 0u;
    const std::uint32_t crowded = entries >= DecalLimits::DecalsPerCellWarning ? 1u : 0u;

    if(sign > 0)
    {
        m_statistics.droppedEntries += dropped;
        m_statistics.crowdedCells += crowded;
    }
    else
    {
        m_statistics.droppedEntries -= dropped;
        m_statistics.crowdedCells -= crowded;
    }
}

void DecalCellHash::EraseSlot(std::uint32_t slot)
{
    // Linear-probing deletion: later entries of the run whose home slot does not lie in (hole, entry] move back into the hole,
    // so every key stays reachable from its home slot without tombstones.
    std::uint32_t hole = slot;
    std::uint32_t probe = (slot + 1u) & m_slotMask;
    m_slotKeys[hole] = EmptyKey;
    m_slots[hole] = GPUDecalCell{};
    MarkDirty(hole);

    while(m_slotKeys[probe] != EmptyKey)
    {
        const std::uint64_t key = m_slotKeys[probe];
        const std::uint32_t home = HashOf(key) & m_slotMask;
        const bool homeBetween = hole <= probe ? (home > hole && home <= probe) : (home > hole || home <= probe);

        if(!homeBetween)
        {
            m_slotKeys[hole] = key;
            m_slots[hole] = m_slots[probe];
            m_cells.at(key).slot = hole;
            MarkDirty(hole);
            m_slotKeys[probe] = EmptyKey;
            m_slots[probe] = GPUDecalCell{};
            MarkDirty(probe);
            hole = probe;
        }

        probe = (probe + 1u) & m_slotMask;
    }
}

void DecalCellHash::Insert(std::uint32_t index, std::int32_t priority, std::uint64_t orderKey, std::uint32_t owner,
    std::span<const std::uint64_t> cells, bool emits)
{
    const Entry entry{index, priority, orderKey, owner, emits};
    const std::size_t loadLimit = (static_cast<std::size_t>(m_slotMask) + 1u) *
        DecalLimits::HashMaximumLoadNumerator / DecalLimits::HashMaximumLoadDenominator;

    for(const std::uint64_t key : cells)
    {
        auto found = m_cells.find(key);

        if(found == m_cells.end())
        {
            std::uint32_t slot = 0;

            if(m_cells.size() >= loadLimit || !FindSlot(key, slot))
            {
                ++m_statistics.refusedCells;
                continue;
            }

            found = m_cells.emplace(key, Cell{slot, {}}).first;
            const std::uint32_t probeLength = ((slot - (HashOf(key) & m_slotMask)) & m_slotMask) + 1u;
            m_statistics.maximumProbe = (std::max)(m_statistics.maximumProbe, probeLength);
        }

        Cell& cell = found->second;
        UpdateCellStatistics(cell, -1);
        cell.entries.insert(std::upper_bound(cell.entries.begin(), cell.entries.end(), entry, Before), entry);
        UpdateCellStatistics(cell, +1);
        WriteSlot(cell, key);
        ++m_ownerCells[owner][key];
    }

    m_statistics.occupiedCells = static_cast<std::uint32_t>(m_cells.size());
}

void DecalCellHash::SetEmits(std::uint32_t index, std::span<const std::uint64_t> cells, bool emits)
{
    for(const std::uint64_t key : cells)
    {
        const auto found = m_cells.find(key);

        if(found == m_cells.end())
        {
            continue;
        }

        Cell& cell = found->second;

        for(Entry& entry : cell.entries)
        {
            if(entry.index == index && entry.emits != emits)
            {
                entry.emits = emits;
                WriteSlot(cell, key);
            }
        }
    }
}

void DecalCellHash::Remove(std::uint32_t index, std::uint32_t owner, std::span<const std::uint64_t> cells)
{
    for(const std::uint64_t key : cells)
    {
        const auto found = m_cells.find(key);

        if(found == m_cells.end())
        {
            continue;
        }

        Cell& cell = found->second;
        const auto entry = std::find_if(cell.entries.begin(), cell.entries.end(), [index](const Entry& candidate)
        {
            return candidate.index == index;
        });

        if(entry == cell.entries.end())
        {
            continue;
        }

        UpdateCellStatistics(cell, -1);
        cell.entries.erase(entry);
        UpdateCellStatistics(cell, +1);

        const auto ownerCells = m_ownerCells.find(owner);

        if(ownerCells != m_ownerCells.end())
        {
            const auto ownerCell = ownerCells->second.find(key);

            if(ownerCell != ownerCells->second.end() && --ownerCell->second == 0u)
            {
                ownerCells->second.erase(ownerCell);
            }

            if(ownerCells->second.empty())
            {
                m_ownerCells.erase(ownerCells);
            }
        }

        if(cell.entries.empty())
        {
            const std::uint32_t slot = cell.slot;
            m_cells.erase(found);
            EraseSlot(slot);
        }
        else
        {
            WriteSlot(cell, key);
        }
    }

    m_statistics.occupiedCells = static_cast<std::uint32_t>(m_cells.size());
}

std::vector<std::uint32_t> DecalCellHash::RemoveOwner(std::uint32_t owner)
{
    std::vector<std::uint32_t> removed;
    const auto ownerCells = m_ownerCells.find(owner);

    if(ownerCells == m_ownerCells.end())
    {
        return removed;
    }

    // Only the cells this owner touched are visited and compacted.
    const std::unordered_map<std::uint64_t, std::uint32_t> touched = std::move(ownerCells->second);
    m_ownerCells.erase(ownerCells);

    for(const auto& [key, references] : touched)
    {
        const auto found = m_cells.find(key);

        if(found == m_cells.end())
        {
            continue;
        }

        Cell& cell = found->second;
        UpdateCellStatistics(cell, -1);
        const auto firstRemoved = std::remove_if(cell.entries.begin(), cell.entries.end(), [&](const Entry& entry)
        {
            if(entry.owner != owner)
            {
                return false;
            }

            removed.push_back(entry.index);
            return true;
        });
        cell.entries.erase(firstRemoved, cell.entries.end());
        UpdateCellStatistics(cell, +1);

        if(cell.entries.empty())
        {
            const std::uint32_t slot = cell.slot;
            m_cells.erase(found);
            EraseSlot(slot);
        }
        else
        {
            WriteSlot(cell, key);
        }
    }

    std::sort(removed.begin(), removed.end());
    removed.erase(std::unique(removed.begin(), removed.end()), removed.end());
    m_statistics.occupiedCells = static_cast<std::uint32_t>(m_cells.size());
    return removed;
}

std::vector<std::uint64_t> DecalCellHash::OwnerCells(std::uint32_t owner) const
{
    std::vector<std::uint64_t> keys;
    const auto ownerCells = m_ownerCells.find(owner);

    if(ownerCells != m_ownerCells.end())
    {
        for(const auto& [key, references] : ownerCells->second)
        {
            keys.push_back(key);
        }
    }

    std::sort(keys.begin(), keys.end());
    return keys;
}

void DecalCellHash::TakeDirtySlots(std::vector<std::uint32_t>& slots)
{
    std::sort(m_dirtySlots.begin(), m_dirtySlots.end());
    slots = std::move(m_dirtySlots);
    m_dirtySlots.clear();

    for(const std::uint32_t slot : slots)
    {
        m_dirtyFlags[slot] = false;
    }
}

std::vector<std::uint32_t> DecalCellHash::Lookup(std::uint64_t key) const
{
    std::vector<std::uint32_t> indices;
    std::uint32_t probe = HashOf(key) & m_slotMask;

    // The GPU's walk (DecalShared.hlsli DecalCellFind): from the home slot to the key or an empty slot.
    for(std::uint32_t step = 0; step <= m_statistics.maximumProbe; ++step)
    {
        const GPUDecalCell& slot = m_slots[probe];
        const std::uint64_t stored = std::uint64_t(slot.keyLow) | (std::uint64_t(slot.keyHigh) << 32u);

        if(stored == EmptyKey)
        {
            break;
        }

        if(stored == key)
        {
            for(std::uint32_t entry = 0; entry < slot.count; ++entry)
            {
                indices.push_back((slot.indices[entry / 2u] >> ((entry & 1u) * 16u)) & 0xFFFFu);
            }

            break;
        }

        probe = (probe + 1u) & m_slotMask;
    }

    return indices;
}

std::uint32_t DecalCellHash::EntryCount(std::uint64_t key) const
{
    const auto found = m_cells.find(key);
    return found == m_cells.end() ? 0u : static_cast<std::uint32_t>(found->second.entries.size());
}

void DecalCellHash::Clear()
{
    const std::uint32_t slotCount = m_slotMask + 1u;
    m_slots.assign(slotCount, GPUDecalCell{});
    m_slotKeys.assign(slotCount, EmptyKey);
    m_cells.clear();
    m_ownerCells.clear();
    m_dirtyFlags.assign(slotCount, true);
    m_dirtySlots.resize(slotCount);

    for(std::uint32_t slot = 0; slot < slotCount; ++slot)
    {
        m_dirtySlots[slot] = slot;
    }

    m_statistics = Statistics{};
}
