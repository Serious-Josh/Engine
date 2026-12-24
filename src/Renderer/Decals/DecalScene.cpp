#include "Renderer/Decals/DecalScene.h"

#include "Scene/Accumulation/PaintCanvas.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <numbers>

namespace
{
    // The decal's world matrix as doubles (rows of the 3x4 affine part).
    struct Affine
    {
        double linear[3][3] = {};
        double translation[3] = {};
    };

    Affine ToAffine(const Matrix4& world)
    {
        Affine affine;

        for(int row = 0; row < 3; ++row)
        {
            for(int column = 0; column < 3; ++column)
            {
                affine.linear[row][column] = world.m[row][column];
            }

            affine.translation[row] = world.m[row][3];
        }

        return affine;
    }

    // The inverse of a 3x3 matrix; false when it is singular or not finite.
    bool Invert(const double matrix[3][3], double inverse[3][3])
    {
        const double cofactor00 = matrix[1][1] * matrix[2][2] - matrix[1][2] * matrix[2][1];
        const double cofactor01 = matrix[1][2] * matrix[2][0] - matrix[1][0] * matrix[2][2];
        const double cofactor02 = matrix[1][0] * matrix[2][1] - matrix[1][1] * matrix[2][0];
        const double determinant = matrix[0][0] * cofactor00 + matrix[0][1] * cofactor01 + matrix[0][2] * cofactor02;

        if(!std::isfinite(determinant) || std::abs(determinant) < 1.0e-12)
        {
            return false;
        }

        const double scale = 1.0 / determinant;
        inverse[0][0] = cofactor00 * scale;
        inverse[0][1] = (matrix[0][2] * matrix[2][1] - matrix[0][1] * matrix[2][2]) * scale;
        inverse[0][2] = (matrix[0][1] * matrix[1][2] - matrix[0][2] * matrix[1][1]) * scale;
        inverse[1][0] = cofactor01 * scale;
        inverse[1][1] = (matrix[0][0] * matrix[2][2] - matrix[0][2] * matrix[2][0]) * scale;
        inverse[1][2] = (matrix[0][2] * matrix[1][0] - matrix[0][0] * matrix[1][2]) * scale;
        inverse[2][0] = cofactor02 * scale;
        inverse[2][1] = (matrix[0][1] * matrix[2][0] - matrix[0][0] * matrix[2][1]) * scale;
        inverse[2][2] = (matrix[0][0] * matrix[1][1] - matrix[0][1] * matrix[1][0]) * scale;
        return true;
    }

    double ColumnLength(const Affine& affine, int column)
    {
        return std::sqrt(affine.linear[0][column] * affine.linear[0][column] +
            affine.linear[1][column] * affine.linear[1][column] + affine.linear[2][column] * affine.linear[2][column]);
    }

    float FadeCosine(float degrees)
    {
        const float clamped = std::clamp(std::isfinite(degrees) ? degrees : 90.0f, 0.0f, 180.0f);
        return std::cos(clamped * std::numbers::pi_v<float> / 180.0f);
    }

    std::array<float, 4> BoundingSphere(const GPUDecalRecord& record, const float corners[8][3])
    {
        double radiusSquared = 0.0;

        for(int corner = 0; corner < 8; ++corner)
        {
            double distanceSquared = 0.0;

            for(int axis = 0; axis < 3; ++axis)
            {
                const double offset = double(corners[corner][axis]) - record.centre[axis];
                distanceSquared += offset * offset;
            }

            radiusSquared = (std::max)(radiusSquared, distanceSquared);
        }

        return {record.centre[0], record.centre[1], record.centre[2], static_cast<float>(std::sqrt(radiusSquared))};
    }
}

bool DecalInstance::operator==(const DecalInstance& other) const
{
    return key == other.key && owner == other.owner && std::memcmp(&world, &other.world, sizeof(Matrix4)) == 0 &&
        priority == other.priority && receiverMask == other.receiverMask &&
        angleFadeStartDegrees == other.angleFadeStartDegrees && angleFadeEndDegrees == other.angleFadeEndDegrees &&
        depthFade == other.depthFade && opacity == other.opacity && materialRow == other.materialRow &&
        blendMode == other.blendMode && visible == other.visible && dynamic == other.dynamic && canvas == other.canvas;
}

std::uint64_t DecalInstanceKey(std::string_view objectID)
{
    std::uint64_t hash = 0xCBF29CE484222325ull;

    for(const char character : objectID)
    {
        hash ^= static_cast<unsigned char>(character);
        hash *= 0x100000001B3ull;
    }

    return hash;
}

std::vector<std::array<float, 4>> MergeDecalRegions(std::vector<std::array<float, 4>> regions, std::size_t maximum)
{
    if(regions.size() <= maximum || maximum == 0)
    {
        return regions;
    }

    struct Group
    {
        std::size_t first = 0;
        std::size_t count = 0;
    };

    // The box around a group's spheres.
    const auto bounds = [&regions](const Group& group)
    {
        std::array<float, 6> box = {FLT_MAX, FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX};

        for(std::size_t index = group.first; index < group.first + group.count; ++index)
        {
            for(int axis = 0; axis < 3; ++axis)
            {
                box[axis] = (std::min)(box[axis], regions[index][axis] - regions[index][3]);
                box[axis + 3] = (std::max)(box[axis + 3], regions[index][axis] + regions[index][3]);
            }
        }

        return box;
    };

    std::vector<Group> groups{{0, regions.size()}};

    while(groups.size() < maximum)
    {
        // Split the group with the most spheres at the median of its longest extent.
        const auto largest = std::max_element(groups.begin(), groups.end(), [](const Group& left, const Group& right)
        {
            return left.count < right.count;
        });

        if(largest->count < 2)
        {
            break;
        }

        const Group split = *largest;
        const std::array<float, 6> box = bounds(split);
        int axis = 0;

        for(int candidate = 1; candidate < 3; ++candidate)
        {
            if(box[candidate + 3] - box[candidate] > box[axis + 3] - box[axis])
            {
                axis = candidate;
            }
        }

        const std::size_t half = split.count / 2;
        const auto begin = regions.begin() + static_cast<std::ptrdiff_t>(split.first);
        std::nth_element(begin, begin + static_cast<std::ptrdiff_t>(half), begin + static_cast<std::ptrdiff_t>(split.count),
            [axis](const std::array<float, 4>& left, const std::array<float, 4>& right)
            {
                return left[axis] < right[axis];
            });
        *largest = Group{split.first, half};
        groups.push_back(Group{split.first + half, split.count - half});
    }

    std::vector<std::array<float, 4>> merged;
    merged.reserve(groups.size());

    for(const Group& group : groups)
    {
        const std::array<float, 6> box = bounds(group);
        const float dx = box[3] - box[0];
        const float dy = box[4] - box[1];
        const float dz = box[5] - box[2];
        merged.push_back({0.5f * (box[0] + box[3]), 0.5f * (box[1] + box[4]), 0.5f * (box[2] + box[5]),
            0.5f * std::sqrt(dx * dx + dy * dy + dz * dz)});
    }

    return merged;
}

bool BuildDecalRecord(const DecalInstance& instance, GPUDecalRecord& record, float corners[8][3])
{
    const Affine affine = ToAffine(instance.world);
    double inverse[3][3] = {};

    if(!Invert(affine.linear, inverse))
    {
        return false;
    }

    record = GPUDecalRecord{};

    for(int axis = 0; axis < 3; ++axis)
    {
        record.centre[axis] = static_cast<float>(affine.translation[axis]);
        record.axisX[axis] = static_cast<float>(inverse[0][axis]);
        record.axisY[axis] = static_cast<float>(inverse[1][axis]);
        record.axisZ[axis] = static_cast<float>(inverse[2][axis]);
    }

    record.opacity = std::clamp(std::isfinite(instance.opacity) ? instance.opacity : 0.0f, 0.0f, 1.0f);
    record.materialRow = instance.materialRow;
    record.flags = (static_cast<std::uint32_t>(instance.blendMode) & GpuDecalFlags::BlendModeMask) |
        (static_cast<std::uint32_t>(instance.receiverMask) << GpuDecalFlags::ReceiverShift) |
        (instance.visible ? GpuDecalFlags::Visible : 0u) | (instance.canvas ? GpuDecalFlags::Canvas : 0u);
    record.depthFade = std::clamp(std::isfinite(instance.depthFade) ? instance.depthFade : 0.0f, 0.0f, 0.5f);

    // The fade must fall: an end at or before the start fades over the next tenth of a degree.
    const float startDegrees = instance.angleFadeStartDegrees;
    const float endDegrees = (std::max)(instance.angleFadeEndDegrees, startDegrees + 0.1f);
    record.angleFadeCosStart = FadeCosine(startDegrees);
    record.angleFadeCosEnd = FadeCosine(endDegrees);
    record.width = static_cast<float>(ColumnLength(affine, 0));
    record.height = static_cast<float>(ColumnLength(affine, 1));
    record.priority = instance.priority;

    const double depth = ColumnLength(affine, 2);

    for(int axis = 0; axis < 3; ++axis)
    {
        record.projection[axis] = static_cast<float>(affine.linear[axis][2] / depth);
    }

    for(int corner = 0; corner < 8; ++corner)
    {
        const double local[3] = {(corner & 1) ? 0.5 : -0.5, (corner & 2) ? 0.5 : -0.5, (corner & 4) ? 0.5 : -0.5};

        for(int axis = 0; axis < 3; ++axis)
        {
            corners[corner][axis] = static_cast<float>(affine.translation[axis] + affine.linear[axis][0] * local[0] +
                affine.linear[axis][1] * local[1] + affine.linear[axis][2] * local[2]);
        }
    }

    for(const float value : record.projection)
    {
        if(!std::isfinite(value))
        {
            return false;
        }
    }

    return std::isfinite(record.width) && std::isfinite(record.height) && record.width > 0.0f && record.height > 0.0f;
}

bool BuildCanvasDecalInstance(const Accumulation::CanvasStore& store, std::uint64_t tileKey, std::uint32_t textureIndex,
    DecalInstance& instance)
{
    std::array<float, 3> centre;
    Accumulation::CanvasPlane plane;

    if(!store.TileFrame(tileKey, centre, plane))
    {
        return false;
    }

    char name[40];
    std::snprintf(name, sizeof(name), "paint-canvas:%016llx", static_cast<unsigned long long>(tileKey));
    instance = DecalInstance{};
    instance.key = DecalInstanceKey(name);
    instance.owner = CanvasDecalOwner;
    instance.world = Matrix4::Identity();

    // Columns: U (texture x) along the tangent, V (texture y up) along the bitangent, the depth along the normal.
    for(int row = 0; row < 3; ++row)
    {
        instance.world.m[row][0] = plane.tangent[row] * Accumulation::CanvasTileSize;
        instance.world.m[row][1] = plane.bitangent[row] * Accumulation::CanvasTileSize;
        instance.world.m[row][2] = plane.normal[row] * (2.0f * Accumulation::CanvasHalfDepth);
        instance.world.m[row][3] = centre[row];
    }

    instance.receiverMask = 0xFFu;
    // Full on the painted face, none on a pane's far side (its normal faces away).
    instance.angleFadeStartDegrees = 60.0f;
    instance.angleFadeEndDegrees = 80.0f;
    instance.depthFade = 0.25f;
    instance.opacity = 1.0f;
    instance.materialRow = textureIndex;
    instance.blendMode = DecalBlendMode::Accumulation;
    instance.visible = true;
    instance.canvas = true;
    return true;
}

DecalScene::DecalScene()
{
    m_records.assign(DecalLimits::TableCapacity, GPUDecalRecord{});
    m_dirtyRecordFlags.assign(DecalLimits::TableCapacity, false);
    m_slotKeys.assign(DecalLimits::TableCapacity, 0u);
    m_lightSlotFlags.assign(DecalLimits::TableCapacity, false);
    // Placed decals take the low range; the runtime range above it (phase P3) is never in this free list.
    m_freeSlots.resize(DecalLimits::PlacedCapacity);

    for(std::uint32_t slot = 0; slot < DecalLimits::PlacedCapacity; ++slot)
    {
        m_freeSlots[slot] = DecalLimits::PlacedCapacity - 1u - slot;
    }

    // Paint canvases: their own range, at the top of the table.
    m_freeCanvasSlots.resize(DecalLimits::CanvasCapacity);

    for(std::uint32_t index = 0; index < DecalLimits::CanvasCapacity; ++index)
    {
        m_freeCanvasSlots[index] = DecalLimits::TableCapacity - 1u - index;
    }
}

void DecalScene::Clear()
{
    // Every resident decal retires as a removal does: its slot returns to the free list once no submitted frame reads it.
    for(const auto& [key, resident] : m_resident)
    {
        m_changedRegions.push_back(resident.sphere);
        FreeSlot(resident.slot);
    }

    m_resident.clear();
    m_ownerKeys.clear();
    m_cells.Clear();
    m_dynamicCells.Clear();
    m_dynamicCount = 0;
    m_canvasCount = 0;
    m_receiverCounts = {};
    std::fill(m_rowCounts.begin(), m_rowCounts.end(), 0u);
    m_visibleRowSlots.clear();
    ++m_visibleVersion;
    ++m_lightInputVersion;
}

std::uint32_t DecalScene::ReceiverGroups() const
{
    std::uint32_t groups = 0;

    for(std::uint32_t bit = 0; bit < m_receiverCounts.size(); ++bit)
    {
        if(m_receiverCounts[bit] != 0)
        {
            groups |= 1u << bit;
        }
    }

    return groups;
}

void DecalScene::CountVisible(const DecalInstance& instance, std::uint32_t slot, int direction)
{
    if(!instance.visible)
    {
        return;
    }

    // Paint canvases: a canvas tile has no material row and never glows; only its receiver groups count.
    if(instance.canvas)
    {
        for(std::uint32_t bit = 0; bit < m_receiverCounts.size(); ++bit)
        {
            if((instance.receiverMask & (1u << bit)) != 0)
            {
                m_receiverCounts[bit] += static_cast<std::uint32_t>(direction);
            }
        }

        return;
    }

    ++m_lightInputVersion;

    if(direction > 0)
    {
        m_visibleRowSlots[instance.materialRow].insert(slot);
    }
    else
    {
        const auto rowSlots = m_visibleRowSlots.find(instance.materialRow);

        if(rowSlots != m_visibleRowSlots.end())
        {
            rowSlots->second.erase(slot);

            if(rowSlots->second.empty())
            {
                m_visibleRowSlots.erase(rowSlots);
            }
        }
    }

    for(std::uint32_t bit = 0; bit < m_receiverCounts.size(); ++bit)
    {
        if((instance.receiverMask & (1u << bit)) != 0)
        {
            m_receiverCounts[bit] += static_cast<std::uint32_t>(direction);
        }
    }

    if(instance.materialRow >= m_rowCounts.size())
    {
        m_rowCounts.resize(std::size_t{instance.materialRow} + 1, 0u);
    }

    // The version moves only when a row gains its first visible decal or loses its last.
    std::uint32_t& rowCount = m_rowCounts[instance.materialRow];
    const bool wasUsed = rowCount != 0;
    rowCount += static_cast<std::uint32_t>(direction);

    if(wasUsed != (rowCount != 0))
    {
        ++m_visibleVersion;
    }

    if(instance.dynamic)
    {
        m_dynamicCount += static_cast<std::uint32_t>(direction);
    }
}

bool DecalScene::AllocateSlot(std::uint32_t& slot, bool canvas)
{
    std::vector<std::uint32_t>& freeSlots = canvas ? m_freeCanvasSlots : m_freeSlots;

    if(freeSlots.empty())
    {
        return false;
    }

    slot = freeSlots.back();
    freeSlots.pop_back();
    return true;
}

void DecalScene::FreeSlot(std::uint32_t slot)
{
    m_records[slot] = GPUDecalRecord{};
    m_slotKeys[slot] = 0u;

    // A freed slot leaves the decal lights (the next selection runs without it).
    if(m_lightSlotFlags[slot])
    {
        m_lightSlotFlags[slot] = false;
        std::erase(m_lightSlots, slot);
    }

    MarkRecord(slot);
    m_pendingRetire.push_back(slot);
}

bool DecalScene::Emits(const DecalInstance& instance) const
{
    return instance.blendMode != DecalBlendMode::Accumulation && instance.materialRow < m_emissiveRows.size() &&
        m_emissiveRows[instance.materialRow];
}

void DecalScene::SetMaterials(std::span<const GPUDecalMaterial> materials)
{
    std::vector<bool> emissiveRows(materials.size(), false);
    bool changed = emissiveRows.size() != m_emissiveRows.size();

    for(std::size_t row = 0; row < materials.size(); ++row)
    {
        emissiveRows[row] = (materials[row].flags & GpuDecalMaterialFlags::Emission) != 0u;
        changed = changed || emissiveRows[row] != m_emissiveRows[row];
    }

    if(!changed)
    {
        return;
    }

    const std::vector<bool> previousRows = std::move(m_emissiveRows);
    m_emissiveRows = std::move(emissiveRows);

    for(auto& [key, resident] : m_resident)
    {
        const std::uint32_t row = resident.instance.materialRow;
        const bool before = row < previousRows.size() && previousRows[row];
        const bool now = row < m_emissiveRows.size() && m_emissiveRows[row];

        if(before != now)
        {
            HashOf(resident.instance).SetEmits(resident.slot, resident.cells, Emits(resident.instance));
        }
    }
}

void DecalScene::ApplyLightFlag(std::uint32_t slot)
{
    GPUDecalRecord& record = m_records[slot];
    record.flags = m_lightSlotFlags[slot] ? (record.flags | GpuDecalFlags::Light) : (record.flags & ~GpuDecalFlags::Light);
}

const std::unordered_set<std::uint32_t>& DecalScene::VisibleSlotsOfRow(std::uint32_t row) const
{
    static const std::unordered_set<std::uint32_t> none;
    const auto rowSlots = m_visibleRowSlots.find(row);
    return rowSlots != m_visibleRowSlots.end() ? rowSlots->second : none;
}

const DecalInstance* DecalScene::InstanceInSlot(std::uint32_t slot) const
{
    if(slot >= m_slotKeys.size() || m_slotKeys[slot] == 0u)
    {
        return nullptr;
    }

    const auto resident = m_resident.find(m_slotKeys[slot]);
    return resident != m_resident.end() && resident->second.slot == slot ? &resident->second.instance : nullptr;
}

void DecalScene::SetLightSlots(std::span<const std::uint32_t> slots)
{
    for(const std::uint32_t slot : m_lightSlots)
    {
        m_lightSlotFlags[slot] = false;
    }

    std::vector<std::uint32_t> previous = std::move(m_lightSlots);
    m_lightSlots.clear();

    for(const std::uint32_t slot : slots)
    {
        if(slot < m_lightSlotFlags.size() && !m_lightSlotFlags[slot] && m_slotKeys[slot] != 0u)
        {
            m_lightSlotFlags[slot] = true;
            m_lightSlots.push_back(slot);
        }
    }

    // Only the records whose flag changes are rewritten.
    for(const std::uint32_t slot : previous)
    {
        if(!m_lightSlotFlags[slot] && (m_records[slot].flags & GpuDecalFlags::Light) != 0u)
        {
            ApplyLightFlag(slot);
            MarkRecord(slot);
        }
    }

    for(const std::uint32_t slot : m_lightSlots)
    {
        if((m_records[slot].flags & GpuDecalFlags::Light) == 0u)
        {
            ApplyLightFlag(slot);
            MarkRecord(slot);
        }
    }
}

void DecalScene::MarkRecord(std::uint32_t slot)
{
    if(!m_dirtyRecordFlags[slot])
    {
        m_dirtyRecordFlags[slot] = true;
        m_dirtyRecords.push_back(slot);
    }
}

bool DecalScene::Add(const DecalInstance& instance)
{
    GPUDecalRecord record;
    float corners[8][3] = {};
    std::vector<std::uint64_t> cells;

    if(!BuildDecalRecord(instance, record, corners) || !DecalCellHash::CellsOfBox(corners, cells))
    {
        return false;
    }

    std::uint32_t slot = 0;

    if(!AllocateSlot(slot, instance.canvas))
    {
        return false;
    }

    m_canvasCount += instance.canvas ? 1u : 0u;
    m_records[slot] = record;
    m_slotKeys[slot] = instance.key;
    ApplyLightFlag(slot);
    MarkRecord(slot);

    // Phase P3: a hidden decal (its level loading) is listed too; its level's reveal only flips its record's visible flag.
    HashOf(instance).Insert(slot, instance.priority, instance.key, instance.owner, cells, Emits(instance));
    CountVisible(instance, slot, 1);

    Resident resident;
    resident.slot = slot;
    resident.instance = instance;
    resident.cells = std::move(cells);
    resident.sphere = BoundingSphere(record, corners);

    if(instance.visible)
    {
        m_changedRegions.push_back(resident.sphere);
    }

    m_resident.emplace(instance.key, std::move(resident));
    m_ownerKeys[instance.owner].insert(instance.key);
    return true;
}

void DecalScene::Erase(std::unordered_map<std::uint64_t, Resident>::iterator resident)
{
    Resident& erased = resident->second;

    const bool dynamic = erased.instance.dynamic;
    m_canvasCount -= erased.instance.canvas ? 1u : 0u;

    HashOf(erased.instance).Remove(erased.slot, erased.instance.owner, erased.cells);
    CountVisible(erased.instance, erased.slot, -1);

    if(erased.instance.visible)
    {
        m_changedRegions.push_back(erased.sphere);
    }

    FreeSlot(erased.slot);
    ForgetOwnerKey(erased.instance.owner, resident->first);
    m_resident.erase(resident);

    if(dynamic)
    {
        ResetEmptyDynamicHash();
    }
}

bool DecalScene::Move(Resident& resident, const DecalInstance& instance)
{
    GPUDecalRecord record;
    float corners[8][3] = {};
    std::vector<std::uint64_t> cells;

    if(!BuildDecalRecord(instance, record, corners) || !DecalCellHash::CellsOfBox(corners, cells))
    {
        return false;
    }

    // Uploads run on the frame's command list before any reader, so the record changes in place.
    m_records[resident.slot] = record;
    ApplyLightFlag(resident.slot);
    MarkRecord(resident.slot);

    if(instance.visible)
    {
        ++m_lightInputVersion;
    }

    if(cells != resident.cells)
    {
        m_dynamicCells.Remove(resident.slot, resident.instance.owner, resident.cells);
        m_dynamicCells.Insert(resident.slot, instance.priority, instance.key, instance.owner, cells, Emits(instance));
        resident.cells = std::move(cells);
    }

    // The regions before and after (the radiance cache relearns both).
    m_changedRegions.push_back(resident.sphere);
    resident.sphere = BoundingSphere(record, corners);
    m_changedRegions.push_back(resident.sphere);
    resident.instance = instance;
    return true;
}

void DecalScene::Restyle(Resident& resident, const DecalInstance& instance)
{
    CountVisible(resident.instance, resident.slot, -1);
    resident.instance.visible = instance.visible;
    resident.instance.opacity = instance.opacity;
    CountVisible(resident.instance, resident.slot, 1);
    ++m_lightInputVersion;

    // Uploads run on the frame's command list before any reader, so the record changes in place.
    GPUDecalRecord& record = m_records[resident.slot];
    record.opacity = std::clamp(std::isfinite(instance.opacity) ? instance.opacity : 0.0f, 0.0f, 1.0f);
    record.flags = instance.visible ? (record.flags | GpuDecalFlags::Visible) : (record.flags & ~GpuDecalFlags::Visible);
    MarkRecord(resident.slot);
    m_changedRegions.push_back(resident.sphere);
}

void DecalScene::ResetEmptyDynamicHash()
{
    if(m_dynamicCells.Empty() && m_dynamicCells.GetStatistics().maximumProbe > 1)
    {
        m_dynamicCells.Clear();
    }
}

void DecalScene::ForgetOwnerKey(std::uint32_t owner, std::uint64_t key)
{
    const auto keys = m_ownerKeys.find(owner);

    if(keys != m_ownerKeys.end())
    {
        keys->second.erase(key);

        if(keys->second.empty())
        {
            m_ownerKeys.erase(keys);
        }
    }
}

DecalScene::Changes DecalScene::Patch(std::span<const DecalInstance> upserts, std::span<const std::uint64_t> removals)
{
    Changes changes;

    for(const std::uint64_t key : removals)
    {
        const auto resident = m_resident.find(key);

        if(resident != m_resident.end())
        {
            Erase(resident);
            ++changes.removed;
        }
    }

    for(const DecalInstance& instance : upserts)
    {
        const auto resident = m_resident.find(instance.key);
        const bool existed = resident != m_resident.end();

        if(existed && resident->second.instance == instance)
        {
            continue;
        }

        // Phase P3: a decal that only turned visible or hidden, or only faded, keeps its slot.
        if(existed)
        {
            DecalInstance restyled = resident->second.instance;
            restyled.visible = instance.visible;
            restyled.opacity = instance.opacity;

            if(restyled == instance)
            {
                Restyle(resident->second, instance);
                ++changes.changed;
                continue;
            }
        }

        // Phase P2: a dynamic decal that only moved keeps its slot.
        if(existed && instance.dynamic && resident->second.instance.dynamic)
        {
            DecalInstance moved = resident->second.instance;
            moved.world = instance.world;

            if(moved == instance && Move(resident->second, instance))
            {
                ++changes.changed;
                continue;
            }
        }

        if(existed)
        {
            // A change re-lists the decal: its cells, priority or visibility may all differ. The slot is freed and a new one
            // taken, so a frame still reading the old record keeps it until its fence (the free list never hands a retiring
            // slot out early).
            Erase(resident);
        }

        if(Add(instance))
        {
            existed ? ++changes.changed : ++changes.added;
        }
        else
        {
            ++changes.refused;

            if(existed)
            {
                ++changes.removed;
            }
        }
    }

    return changes;
}

DecalScene::Changes DecalScene::Apply(std::span<const DecalInstance> instances)
{
    std::vector<std::uint64_t> removals;
    std::unordered_map<std::uint64_t, bool> wanted;
    wanted.reserve(instances.size());

    for(const DecalInstance& instance : instances)
    {
        wanted.emplace(instance.key, true);
    }

    for(const auto& [key, resident] : m_resident)
    {
        // Paint canvases are not the scene's decals: a full set never removes them.
        if(!resident.instance.canvas && !wanted.contains(key))
        {
            removals.push_back(key);
        }
    }

    std::sort(removals.begin(), removals.end());
    return Patch(instances, removals);
}

DecalScene::Changes DecalScene::RemoveOwner(std::uint32_t owner)
{
    Changes changes;
    const auto ownerKeys = m_ownerKeys.find(owner);

    if(ownerKeys == m_ownerKeys.end())
    {
        return changes;
    }

    // The hashes drop the owner's decals from the cells they touched, compacting only those; then each decal's slot is freed.
    m_cells.RemoveOwner(owner);
    m_dynamicCells.RemoveOwner(owner);
    const std::unordered_set<std::uint64_t> keys = std::move(ownerKeys->second);
    m_ownerKeys.erase(ownerKeys);

    for(const std::uint64_t key : keys)
    {
        const auto resident = m_resident.find(key);

        if(resident == m_resident.end())
        {
            continue;
        }

        CountVisible(resident->second.instance, resident->second.slot, -1);
        m_canvasCount -= resident->second.instance.canvas ? 1u : 0u;

        if(resident->second.instance.visible)
        {
            m_changedRegions.push_back(resident->second.sphere);
        }

        FreeSlot(resident->second.slot);
        m_resident.erase(resident);
        ++changes.removed;
    }

    ResetEmptyDynamicHash();
    return changes;
}

void DecalScene::Collect(std::uint64_t completedFence)
{
    bool collected = false;

    while(!m_retired.empty() && m_retired.front().first <= completedFence)
    {
        for(const std::uint32_t slot : m_retired.front().second)
        {
            (slot >= DecalLimits::CanvasFirstSlot ? m_freeCanvasSlots : m_freeSlots).push_back(slot);
        }

        m_retired.pop_front();
        collected = true;
    }

    // Highest first again, so the lowest free slot is taken next. Only after a collection: the cost follows the change.
    if(collected)
    {
        std::sort(m_freeSlots.begin(), m_freeSlots.end(), std::greater<std::uint32_t>());
        std::sort(m_freeCanvasSlots.begin(), m_freeCanvasSlots.end(), std::greater<std::uint32_t>());
    }
}

void DecalScene::Retire(std::uint64_t fence)
{
    if(m_pendingRetire.empty())
    {
        return;
    }

    if(!m_retired.empty() && m_retired.back().first == fence)
    {
        m_retired.back().second.insert(m_retired.back().second.end(), m_pendingRetire.begin(), m_pendingRetire.end());
    }
    else
    {
        m_retired.emplace_back(fence, std::move(m_pendingRetire));
    }

    m_pendingRetire.clear();
}

void DecalScene::CollectAll()
{
    Retire(0);
    Collect((std::numeric_limits<std::uint64_t>::max)());
}

std::uint32_t DecalScene::RetiredSlotCount() const
{
    std::size_t count = m_pendingRetire.size();

    for(const auto& [fence, slots] : m_retired)
    {
        count += slots.size();
    }

    return static_cast<std::uint32_t>(count);
}

std::uint32_t DecalScene::SlotOf(std::uint64_t key) const
{
    const auto resident = m_resident.find(key);
    return resident == m_resident.end() ? UINT32_MAX : resident->second.slot;
}

void DecalScene::TakeDirtyRecords(std::vector<std::uint32_t>& records)
{
    std::sort(m_dirtyRecords.begin(), m_dirtyRecords.end());
    records = std::move(m_dirtyRecords);
    m_dirtyRecords.clear();

    for(const std::uint32_t slot : records)
    {
        m_dirtyRecordFlags[slot] = false;
    }
}

void DecalScene::TakeChangedRegions(std::vector<std::array<float, 4>>& regions)
{
    regions = std::move(m_changedRegions);
    m_changedRegions.clear();
}
