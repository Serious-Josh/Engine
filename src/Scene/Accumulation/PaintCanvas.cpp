#include "Scene/Accumulation/PaintCanvas.h"

#include <zstd.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numbers>

namespace Accumulation
{
namespace
{
    constexpr std::uint32_t CanvasMagic = 0x31564341u;  // "ACV1"
    constexpr std::uint32_t CanvasVersion = 1u;
    constexpr int CompressionLevel = 3;
    constexpr std::size_t TileBytes = CanvasTexelCount * sizeof(std::uint32_t);

    using Vector = std::array<float, 3>;

    float Dot(const Vector& a, const Vector& b)
    {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    }

    Vector Cross(const Vector& a, const Vector& b)
    {
        return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    }

    bool Normalize(Vector& value)
    {
        const float length = std::sqrt(Dot(value, value));

        if(!(length > 1.0e-6f) || !std::isfinite(length))
        {
            return false;
        }

        for(float& component : value)
        {
            component /= length;
        }

        return true;
    }

    // A painting dab reuses a plane this aligned with its normal.
    const float PlaneCosine = std::cos(CanvasPlaneAngleDegrees * std::numbers::pi_v<float> / 180.0f);

    void AppendWord(std::vector<std::byte>& bytes, std::uint32_t value)
    {
        for(int shift = 0; shift < 32; shift += 8)
        {
            bytes.push_back(static_cast<std::byte>((value >> shift) & 0xFFu));
        }
    }

    void AppendFloat(std::vector<std::byte>& bytes, float value)
    {
        AppendWord(bytes, std::bit_cast<std::uint32_t>(value));
    }

    struct Reader
    {
        std::span<const std::byte> bytes;
        std::size_t offset = 0;

        bool Word(std::uint32_t& value)
        {
            if(bytes.size() - offset < 4)
            {
                return false;
            }

            value = 0;

            for(int index = 0; index < 4; ++index)
            {
                value |= static_cast<std::uint32_t>(bytes[offset + index]) << (8 * index);
            }

            offset += 4;
            return true;
        }

        bool Float(float& value)
        {
            std::uint32_t word = 0;

            if(!Word(word))
            {
                return false;
            }

            value = std::bit_cast<float>(word);
            return std::isfinite(value);
        }

        bool Vector3(Vector& value)
        {
            return Float(value[0]) && Float(value[1]) && Float(value[2]);
        }
    };

    std::uint32_t CountNonZero(const std::vector<std::uint32_t>& texels)
    {
        return static_cast<std::uint32_t>(std::count_if(texels.begin(), texels.end(), [](std::uint32_t texel) { return texel != 0u; }));
    }
}

bool MakeCanvasPlane(const std::array<float, 3>& point, const std::array<float, 3>& normal, CanvasPlane& plane)
{
    Vector n = normal;

    if(!Normalize(n) || !std::isfinite(Dot(point, point)))
    {
        return false;
    }

    // The tangent: horizontal on walls (world up cross the normal), world X on floors and ceilings.
    Vector tangent = Cross({0.0f, 1.0f, 0.0f}, n);

    if(!(std::fabs(n[1]) < 0.99f) || !Normalize(tangent))
    {
        tangent = {1.0f - n[0] * n[0], -n[0] * n[1], -n[0] * n[2]};

        if(!Normalize(tangent))
        {
            return false;
        }
    }

    plane.normal = n;
    plane.tangent = tangent;
    plane.bitangent = Cross(n, tangent);
    plane.offset = Dot(n, point);
    return true;
}

bool CanvasTileKey(std::uint32_t plane, std::int32_t u, std::int32_t v, std::uint64_t& key)
{
    const std::int64_t biasedU = static_cast<std::int64_t>(u) + CanvasCellBias;
    const std::int64_t biasedV = static_cast<std::int64_t>(v) + CanvasCellBias;

    if(plane == 0u || plane >= CanvasPlaneLimit || biasedU < 0 || biasedV < 0 || biasedU >= 2 * CanvasCellBias ||
        biasedV >= 2 * CanvasCellBias)
    {
        return false;
    }

    key = (static_cast<std::uint64_t>(plane) << 40u) | (static_cast<std::uint64_t>(biasedU) << 20u) |
        static_cast<std::uint64_t>(biasedV);
    return true;
}

void CanvasTileCoordinate(std::uint64_t key, std::uint32_t& plane, std::int32_t& u, std::int32_t& v)
{
    plane = static_cast<std::uint32_t>(key >> 40u);
    u = static_cast<std::int32_t>((key >> 20u) & 0xFFFFFu) - CanvasCellBias;
    v = static_cast<std::int32_t>(key & 0xFFFFFu) - CanvasCellBias;
}

std::uint32_t CanvasWeight(float distanceSquared, float radius, std::uint8_t hardness)
{
    const float radiusSquared = radius * radius;

    if(!(distanceSquared < radiusSquared) || !(radiusSquared > 0.0f))
    {
        return 0u;
    }

    // As VoxelWeight: falls off with the squared distance (12-bit fraction), hardness widening the full-strength core.
    const std::uint32_t fraction = (std::min)(WeightOne, static_cast<std::uint32_t>(distanceSquared / radiusSquared * 4096.0f));
    const std::uint32_t base = WeightOne - fraction;
    return (std::min)(WeightOne, base * 256u / (256u - hardness));
}

std::optional<std::uint32_t> CanvasStore::PlaneFor(const std::array<float, 3>& point, const std::array<float, 3>& normal,
    bool create)
{
    Vector n = normal;

    if(!Normalize(n))
    {
        return std::nullopt;
    }

    // The closest matching plane (the lowest id on a tie, so the choice is the same every run).
    std::optional<std::uint32_t> best;
    float bestDistance = CanvasPlaneDistance;

    for(const auto& [id, plane] : m_planes)
    {
        const float distance = std::fabs(Dot(plane.normal, point) - plane.offset);

        if(Dot(plane.normal, n) >= PlaneCosine && distance <= bestDistance && (!best || distance < bestDistance))
        {
            best = id;
            bestDistance = distance;
        }
    }

    if(best || !create || m_nextPlane >= CanvasPlaneLimit)
    {
        return best;
    }

    CanvasPlane plane;

    if(!MakeCanvasPlane(point, n, plane))
    {
        return std::nullopt;
    }

    const std::uint32_t id = m_nextPlane++;
    m_planes.emplace(id, plane);
    return id;
}

std::vector<std::uint32_t> CanvasStore::PlanesMatching(const std::array<float, 3>& point, const std::array<float, 3>& normal) const
{
    std::vector<std::uint32_t> planes;
    Vector n = normal;

    if(!Normalize(n))
    {
        return planes;
    }

    for(const auto& [id, plane] : m_planes)
    {
        if(Dot(plane.normal, n) >= PlaneCosine && std::fabs(Dot(plane.normal, point) - plane.offset) <= CanvasPlaneDistance)
        {
            planes.push_back(id);
        }
    }

    return planes;
}

CanvasTile* CanvasStore::TileForWrite(std::uint64_t key, bool create, const OwnerOf& ownerOf, CanvasSnapshot* snapshot)
{
    const auto found = m_tiles.find(key);

    if(found == m_tiles.end() && !create)
    {
        return nullptr;
    }

    std::optional<std::uint32_t> owner;

    if(found == m_tiles.end())
    {
        std::array<float, 3> centre;
        CanvasPlane plane;

        if(!TileFrame(key, centre, plane))
        {
            return nullptr;
        }

        owner = ownerOf ? ownerOf(centre) : std::optional<std::uint32_t>(0u);

        if(!owner || m_tiles.size() >= CanvasTileCapacity)
        {
            ++m_tilesDropped;
            return nullptr;
        }
    }

    // The snapshot takes the tile as it was before this stroke first changed it (absent: undo removes it).
    if(snapshot && snapshot->seen.insert(key).second)
    {
        snapshot->keys.push_back(key);

        if(found != m_tiles.end())
        {
            snapshot->before.emplace(key, found->second);
        }
    }

    if(found != m_tiles.end())
    {
        return &found->second;
    }

    CanvasTile& tile = m_tiles[key];
    m_ownerOf[key] = *owner;
    m_byOwner[*owner].insert(key);
    MarkAdded(key);
    return &tile;
}

void CanvasStore::MarkAdded(std::uint64_t key)
{
    m_added.insert(key);
    m_dirty.erase(key);
}

void CanvasStore::MarkDirty(std::uint64_t key, std::int32_t x0, std::int32_t y0, std::int32_t x1, std::int32_t y1)
{
    if(m_added.contains(key))
    {
        return;
    }

    const auto [entry, inserted] = m_dirty.try_emplace(key, std::array<std::int32_t, 4>{x0, y0, x1, y1});

    if(!inserted)
    {
        std::array<std::int32_t, 4>& rectangle = entry->second;
        rectangle = {(std::min)(rectangle[0], x0), (std::min)(rectangle[1], y0), (std::max)(rectangle[2], x1),
            (std::max)(rectangle[3], y1)};
    }
}

void CanvasStore::EraseTile(std::uint64_t key)
{
    const auto found = m_tiles.find(key);

    if(found == m_tiles.end())
    {
        return;
    }

    m_tiles.erase(found);
    const auto owner = m_ownerOf.find(key);

    if(owner != m_ownerOf.end())
    {
        const auto keys = m_byOwner.find(owner->second);

        if(keys != m_byOwner.end())
        {
            keys->second.erase(key);

            if(keys->second.empty())
            {
                m_byOwner.erase(keys);
            }
        }

        m_ownerOf.erase(owner);
    }

    // A tile the renderer never had needs nothing; one it had is removed.
    if(m_added.erase(key) == 0u)
    {
        m_removed.insert(key);
    }

    m_dirty.erase(key);
}

void CanvasStore::ApplySample(std::uint32_t planeID, const CanvasPlane& plane, const QuantizedSplat& amounts, const Splat& splat,
    const OwnerOf& ownerOf, CanvasSnapshot* snapshot, std::vector<std::uint64_t>& touched)
{
    // The sphere against the plane: its height above it and the disc it cuts.
    const float height = Dot(plane.normal, splat.position) - plane.offset;
    const float radius = (std::min)(splat.radius, MaximumSplatRadius);
    const float heightSquared = height * height;

    if(!(heightSquared < radius * radius))
    {
        return;
    }

    const float disc = std::sqrt(radius * radius - heightSquared);
    const float centreU = Dot(plane.tangent, splat.position);
    const float centreV = Dot(plane.bitangent, splat.position);
    const bool erase = splat.mode == SplatMode::Erase;
    const std::int32_t firstU = static_cast<std::int32_t>(std::floor(centreU - disc));
    const std::int32_t lastU = static_cast<std::int32_t>(std::floor(centreU + disc));
    const std::int32_t firstV = static_cast<std::int32_t>(std::floor(centreV - disc));
    const std::int32_t lastV = static_cast<std::int32_t>(std::floor(centreV + disc));
    const float texels = static_cast<float>(CanvasTexels);

    for(std::int32_t tileV = firstV; tileV <= lastV; ++tileV)
    {
        for(std::int32_t tileU = firstU; tileU <= lastU; ++tileU)
        {
            std::uint64_t key = 0;

            if(!CanvasTileKey(planeID, tileU, tileV, key))
            {
                continue;
            }

            // Texel x's centre is at U = tileU + (x + 0.5) / 512; row y's at V = tileV + 1 - (y + 0.5) / 512.
            const std::int32_t x0 = (std::max)(0, static_cast<std::int32_t>(std::ceil((centreU - disc - tileU) * texels - 0.5f)));
            const std::int32_t x1 = (std::min)(CanvasTexels - 1,
                static_cast<std::int32_t>(std::floor((centreU + disc - tileU) * texels - 0.5f)));
            const std::int32_t y0 = (std::max)(0,
                static_cast<std::int32_t>(std::ceil((tileV + 1 - (centreV + disc)) * texels - 0.5f)));
            const std::int32_t y1 = (std::min)(CanvasTexels - 1,
                static_cast<std::int32_t>(std::floor((tileV + 1 - (centreV - disc)) * texels - 0.5f)));

            if(x0 > x1 || y0 > y1)
            {
                continue;
            }

            CanvasTile* tile = nullptr;
            bool tileLooked = false;
            std::int32_t changedX0 = CanvasTexels;
            std::int32_t changedY0 = CanvasTexels;
            std::int32_t changedX1 = -1;
            std::int32_t changedY1 = -1;

            for(std::int32_t y = y0; y <= y1; ++y)
            {
                const float dv = tileV + 1.0f - (static_cast<float>(y) + 0.5f) / texels - centreV;

                for(std::int32_t x = x0; x <= x1; ++x)
                {
                    const float du = tileU + (static_cast<float>(x) + 0.5f) / texels - centreU;
                    const std::uint32_t weight = CanvasWeight(du * du + dv * dv + heightSquared, radius, splat.hardness);

                    if(weight == 0u)
                    {
                        continue;
                    }

                    // The tile is found (or made) at its first texel the sample reaches; an eraser makes none.
                    if(!tileLooked)
                    {
                        tileLooked = true;
                        tile = TileForWrite(key, !erase, ownerOf, snapshot);
                    }

                    if(!tile)
                    {
                        break;
                    }

                    std::uint32_t& texel = tile->texels[static_cast<std::size_t>(y) * CanvasTexels + x];
                    const std::uint32_t updated = ApplyToVoxel(texel, amounts.dryAmounts, weight, splat.mode);

                    if(updated == texel)
                    {
                        continue;
                    }

                    tile->nonZero += (texel == 0u ? 1u : 0u);
                    tile->nonZero -= (updated == 0u ? 1u : 0u);
                    texel = updated;
                    changedX0 = (std::min)(changedX0, x);
                    changedY0 = (std::min)(changedY0, y);
                    changedX1 = (std::max)(changedX1, x);
                    changedY1 = (std::max)(changedY1, y);
                }

                if(tileLooked && !tile)
                {
                    break;
                }
            }

            if(changedX1 >= 0)
            {
                MarkDirty(key, changedX0, changedY0, changedX1 + 1, changedY1 + 1);
                touched.push_back(key);
            }
        }
    }
}

void CanvasStore::Apply(std::span<const CanvasDab> dabs, const OwnerOf& ownerOf, CanvasSnapshot* snapshot)
{
    std::vector<std::uint64_t> touched;
    // The samples of one dab share its point and normal: its plane is chosen once.
    std::optional<std::pair<Vector, Vector>> lastDab;
    std::vector<std::uint32_t> planes;

    for(const CanvasDab& dab : dabs)
    {
        QuantizedSplat amounts;
        Splat splat = dab.splat;
        splat.radius = (std::max)(splat.radius, CanvasMinimumRadius);

        // Only the dry amounts live on canvases; Quantize packs them (its own rounding of the centre is not used here).
        if(!Quantize(splat, amounts) || amounts.dryAmounts == 0u)
        {
            continue;
        }

        const bool erase = splat.mode == SplatMode::Erase;

        if(!lastDab || lastDab->first != dab.point || lastDab->second != dab.normal)
        {
            lastDab = std::make_pair(dab.point, dab.normal);
            planes.clear();

            if(erase)
            {
                planes = PlanesMatching(dab.point, dab.normal);
            }
            else if(const std::optional<std::uint32_t> plane = PlaneFor(dab.point, dab.normal, true))
            {
                planes.push_back(*plane);
            }
        }

        for(const std::uint32_t planeID : planes)
        {
            const CanvasPlane plane = m_planes.at(planeID);
            ApplySample(planeID, plane, amounts, splat, ownerOf, snapshot, touched);
        }

        ++m_dabsApplied;
    }

    // Tiles an eraser emptied go.
    for(const std::uint64_t key : touched)
    {
        const CanvasTile* tile = Find(key);

        if(tile && tile->nonZero == 0u)
        {
            EraseTile(key);
        }
    }
}

void CanvasStore::InsertOwner(std::uint32_t owner, CanvasLevel level)
{
    // The level's planes get this store's ids: an identical plane already here keeps its id (a level that unloads and loads
    // again, or Play's restore, finds its tiles under the same keys, so the brush's undo still applies), others the next ids.
    // Its tile keys follow.
    std::map<std::uint32_t, std::uint32_t> remapped;

    for(const auto& [id, plane] : level.planes)
    {
        const auto same = std::find_if(m_planes.begin(), m_planes.end(), [&plane](const auto& entry) { return entry.second == plane; });

        if(same != m_planes.end())
        {
            remapped[id] = same->first;
            continue;
        }

        if(m_nextPlane >= CanvasPlaneLimit)
        {
            break;
        }

        remapped[id] = m_nextPlane;
        m_planes.emplace(m_nextPlane++, plane);
    }

    for(auto& [savedKey, tile] : level.tiles)
    {
        std::uint32_t savedPlane = 0;
        std::int32_t u = 0;
        std::int32_t v = 0;
        CanvasTileCoordinate(savedKey, savedPlane, u, v);
        const auto plane = remapped.find(savedPlane);
        std::uint64_t key = 0;

        if(plane == remapped.end() || !CanvasTileKey(plane->second, u, v, key) || m_tiles.size() >= CanvasTileCapacity ||
            tile.texels.size() != CanvasTexelCount)
        {
            ++m_tilesDropped;
            continue;
        }

        tile.nonZero = CountNonZero(tile.texels);

        if(tile.nonZero == 0u)
        {
            continue;
        }

        m_tiles[key] = std::move(tile);
        m_ownerOf[key] = owner;
        m_byOwner[owner].insert(key);
        MarkAdded(key);
    }
}

void CanvasStore::RemoveOwner(std::uint32_t owner)
{
    const auto found = m_byOwner.find(owner);

    if(found == m_byOwner.end())
    {
        return;
    }

    const std::vector<std::uint64_t> keys(found->second.begin(), found->second.end());

    for(const std::uint64_t key : keys)
    {
        EraseTile(key);
    }
}

void CanvasStore::Clear()
{
    m_planes.clear();
    m_nextPlane = 1;
    m_tiles.clear();
    m_ownerOf.clear();
    m_byOwner.clear();
    m_reset = true;
    m_removed.clear();
    m_added.clear();
    m_dirty.clear();
}

CanvasLevel CanvasStore::CopyOwner(std::uint32_t owner) const
{
    CanvasLevel level;
    const auto found = m_byOwner.find(owner);

    if(found == m_byOwner.end())
    {
        return level;
    }

    for(const std::uint64_t key : found->second)
    {
        level.tiles.emplace(key, m_tiles.at(key));
        std::uint32_t plane = 0;
        std::int32_t u = 0;
        std::int32_t v = 0;
        CanvasTileCoordinate(key, plane, u, v);
        level.planes.emplace(plane, m_planes.at(plane));
    }

    return level;
}

CanvasTileSet CanvasStore::CopyTiles(std::span<const std::uint64_t> keys) const
{
    CanvasTileSet tiles;

    for(const std::uint64_t key : keys)
    {
        if(const CanvasTile* tile = Find(key))
        {
            tiles.emplace(key, *tile);
        }
    }

    return tiles;
}

void CanvasStore::ReplaceTiles(std::uint32_t owner, std::span<const std::uint64_t> keys, const CanvasTileSet& tiles)
{
    for(const std::uint64_t key : keys)
    {
        const auto replacement = tiles.find(key);

        if(replacement == tiles.end() || replacement->second.nonZero == 0u)
        {
            EraseTile(key);
            continue;
        }

        const auto found = m_tiles.find(key);

        if(found != m_tiles.end())
        {
            found->second = replacement->second;
            MarkDirty(key, 0, 0, CanvasTexels, CanvasTexels);
            continue;
        }

        std::uint32_t plane = 0;
        std::int32_t u = 0;
        std::int32_t v = 0;
        CanvasTileCoordinate(key, plane, u, v);

        if(!m_planes.contains(plane) || m_tiles.size() >= CanvasTileCapacity)
        {
            ++m_tilesDropped;
            continue;
        }

        m_tiles[key] = replacement->second;
        m_ownerOf[key] = owner;
        m_byOwner[owner].insert(key);
        MarkAdded(key);
    }
}

std::size_t CanvasStore::OwnerTileCount(std::uint32_t owner) const
{
    const auto found = m_byOwner.find(owner);
    return found == m_byOwner.end() ? 0u : found->second.size();
}

const CanvasTile* CanvasStore::Find(std::uint64_t key) const
{
    const auto found = m_tiles.find(key);
    return found == m_tiles.end() ? nullptr : &found->second;
}

const CanvasPlane* CanvasStore::FindPlane(std::uint32_t id) const
{
    const auto found = m_planes.find(id);
    return found == m_planes.end() ? nullptr : &found->second;
}

bool CanvasStore::TileFrame(std::uint64_t key, std::array<float, 3>& centre, CanvasPlane& plane) const
{
    std::uint32_t id = 0;
    std::int32_t u = 0;
    std::int32_t v = 0;
    CanvasTileCoordinate(key, id, u, v);
    const CanvasPlane* found = FindPlane(id);

    if(!found)
    {
        return false;
    }

    plane = *found;
    const float centreU = (static_cast<float>(u) + 0.5f) * CanvasTileSize;
    const float centreV = (static_cast<float>(v) + 0.5f) * CanvasTileSize;

    for(int axis = 0; axis < 3; ++axis)
    {
        centre[axis] = plane.normal[axis] * plane.offset + plane.tangent[axis] * centreU + plane.bitangent[axis] * centreV;
    }

    return true;
}

std::array<float, 4> CanvasStore::Read(const std::array<float, 3>& position, const std::array<float, 3>& normal) const
{
    std::array<float, 4> amounts = {};

    for(const std::uint32_t planeID : PlanesMatching(position, normal))
    {
        const CanvasPlane& plane = m_planes.at(planeID);
        const float u = Dot(plane.tangent, position);
        const float v = Dot(plane.bitangent, position);
        const std::int32_t tileU = static_cast<std::int32_t>(std::floor(u));
        const std::int32_t tileV = static_cast<std::int32_t>(std::floor(v));
        std::uint64_t key = 0;
        const CanvasTile* tile = CanvasTileKey(planeID, tileU, tileV, key) ? Find(key) : nullptr;

        if(!tile)
        {
            continue;
        }

        const std::int32_t x = std::clamp(static_cast<std::int32_t>((u - tileU) * CanvasTexels), 0, CanvasTexels - 1);
        const std::int32_t y = std::clamp(static_cast<std::int32_t>((tileV + 1 - v) * CanvasTexels), 0, CanvasTexels - 1);
        const std::uint32_t texel = tile->texels[static_cast<std::size_t>(y) * CanvasTexels + x];

        for(int channel = 0; channel < 4; ++channel)
        {
            amounts[channel] += static_cast<float>((texel >> (8 * channel)) & 0xFFu) / (channel == 3 ? 127.5f : 255.0f);
        }
    }

    return amounts;
}

void CanvasStore::TakeFrame(CanvasFrame& frame)
{
    frame = {};
    frame.reset = m_reset;
    frame.removed.assign(m_removed.begin(), m_removed.end());
    std::sort(frame.removed.begin(), frame.removed.end());

    for(const std::uint64_t key : m_added)
    {
        if(m_tiles.contains(key))
        {
            frame.added.push_back(key);
        }
    }

    std::sort(frame.added.begin(), frame.added.end());

    for(const auto& [key, rectangle] : m_dirty)
    {
        if(m_tiles.contains(key))
        {
            frame.dirty.push_back({key, rectangle[0], rectangle[1], rectangle[2], rectangle[3]});
        }
    }

    std::sort(frame.dirty.begin(), frame.dirty.end(), [](const CanvasFrame::Rectangle& left, const CanvasFrame::Rectangle& right)
    {
        return left.key < right.key;
    });

    m_reset = false;
    m_removed.clear();
    m_added.clear();
    m_dirty.clear();
    m_dabsApplied = 0;
    m_tilesDropped = 0;
}

CanvasStore::Statistics CanvasStore::GetStatistics() const
{
    Statistics statistics;
    statistics.tiles = static_cast<std::uint32_t>(m_tiles.size());
    statistics.planes = static_cast<std::uint32_t>(m_planes.size());
    statistics.dabsApplied = m_dabsApplied;
    statistics.tilesDropped = m_tilesDropped;
    return statistics;
}

void CanvasStore::MipTexels(const CanvasTile& tile, std::uint32_t level, std::int32_t x0, std::int32_t y0, std::int32_t x1,
    std::int32_t y1, std::vector<std::uint32_t>& texels)
{
    texels.clear();
    const std::int32_t size = CanvasTexels >> level;
    x0 = std::clamp(x0, 0, size);
    x1 = std::clamp(x1, x0, size);
    y0 = std::clamp(y0, 0, size);
    y1 = std::clamp(y1, y0, size);
    texels.reserve(static_cast<std::size_t>(x1 - x0) * static_cast<std::size_t>(y1 - y0));
    const std::int32_t block = 1 << level;
    const std::uint32_t count = static_cast<std::uint32_t>(block * block);

    for(std::int32_t y = y0; y < y1; ++y)
    {
        for(std::int32_t x = x0; x < x1; ++x)
        {
            std::array<std::uint32_t, 4> sums = {};

            for(std::int32_t sourceY = y * block; sourceY < (y + 1) * block; ++sourceY)
            {
                const std::uint32_t* row = tile.texels.data() + static_cast<std::size_t>(sourceY) * CanvasTexels;

                for(std::int32_t sourceX = x * block; sourceX < (x + 1) * block; ++sourceX)
                {
                    const std::uint32_t texel = row[sourceX];
                    sums[0] += texel & 0xFFu;
                    sums[1] += (texel >> 8u) & 0xFFu;
                    sums[2] += (texel >> 16u) & 0xFFu;
                    sums[3] += texel >> 24u;
                }
            }

            std::uint32_t packed = 0;

            for(std::uint32_t channel = 0; channel < 4; ++channel)
            {
                packed |= ((sums[channel] + count / 2u) / count) << (8u * channel);
            }

            texels.push_back(packed);
        }
    }
}

std::vector<std::byte> CanvasStore::Encode(const CanvasLevel& level)
{
    std::vector<std::uint64_t> keys;

    for(const auto& [key, tile] : level.tiles)
    {
        if(tile.nonZero != 0u && tile.texels.size() == CanvasTexelCount)
        {
            keys.push_back(key);
        }
    }

    std::sort(keys.begin(), keys.end());
    std::vector<std::byte> bytes;

    if(keys.empty())
    {
        return bytes;
    }

    // Only the planes the tiles use.
    std::map<std::uint32_t, CanvasPlane> planes;

    for(const std::uint64_t key : keys)
    {
        std::uint32_t plane = 0;
        std::int32_t u = 0;
        std::int32_t v = 0;
        CanvasTileCoordinate(key, plane, u, v);
        const auto found = level.planes.find(plane);

        if(found != level.planes.end())
        {
            planes.emplace(plane, found->second);
        }
    }

    AppendWord(bytes, CanvasMagic);
    AppendWord(bytes, CanvasVersion);
    AppendWord(bytes, static_cast<std::uint32_t>(planes.size()));

    for(const auto& [id, plane] : planes)
    {
        AppendWord(bytes, id);

        for(const std::array<float, 3>* axis : {&plane.normal, &plane.tangent, &plane.bitangent})
        {
            for(const float value : *axis)
            {
                AppendFloat(bytes, value);
            }
        }

        AppendFloat(bytes, plane.offset);
    }

    std::uint32_t written = 0;
    const std::size_t countOffset = bytes.size();
    AppendWord(bytes, 0u);
    std::vector<std::byte> compressed(ZSTD_compressBound(TileBytes));

    for(const std::uint64_t key : keys)
    {
        std::uint32_t plane = 0;
        std::int32_t u = 0;
        std::int32_t v = 0;
        CanvasTileCoordinate(key, plane, u, v);

        if(!planes.contains(plane))
        {
            continue;
        }

        const CanvasTile& tile = level.tiles.at(key);
        const std::size_t size = ZSTD_compress(compressed.data(), compressed.size(), tile.texels.data(), TileBytes,
            CompressionLevel);

        if(ZSTD_isError(size))
        {
            continue;
        }

        AppendWord(bytes, static_cast<std::uint32_t>(key));
        AppendWord(bytes, static_cast<std::uint32_t>(key >> 32u));
        AppendWord(bytes, static_cast<std::uint32_t>(size));
        bytes.insert(bytes.end(), compressed.begin(), compressed.begin() + static_cast<std::ptrdiff_t>(size));
        ++written;
    }

    for(int index = 0; index < 4; ++index)
    {
        bytes[countOffset + index] = static_cast<std::byte>((written >> (8 * index)) & 0xFFu);
    }

    return bytes;
}

bool CanvasStore::Decode(std::span<const std::byte> bytes, CanvasLevel& level, std::string* error)
{
    level = {};
    Reader reader{bytes};

    const auto fail = [&](const char* message)
    {
        level = {};

        if(error)
        {
            *error = message;
        }

        return false;
    };

    std::uint32_t magic = 0;
    std::uint32_t version = 0;
    std::uint32_t planeCount = 0;

    if(!reader.Word(magic) || !reader.Word(version) || magic != CanvasMagic)
    {
        return fail("not a paint canvas section");
    }

    if(version != CanvasVersion)
    {
        return fail("a paint canvas section of another version");
    }

    if(!reader.Word(planeCount) || planeCount > CanvasTileCapacity)
    {
        return fail("a damaged canvas plane table");
    }

    for(std::uint32_t index = 0; index < planeCount; ++index)
    {
        std::uint32_t id = 0;
        CanvasPlane plane;

        if(!reader.Word(id) || !reader.Vector3(plane.normal) || !reader.Vector3(plane.tangent) ||
            !reader.Vector3(plane.bitangent) || !reader.Float(plane.offset) || id == 0u || id >= CanvasPlaneLimit ||
            !level.planes.emplace(id, plane).second)
        {
            return fail("a damaged canvas plane");
        }
    }

    std::uint32_t tileCount = 0;

    if(!reader.Word(tileCount) || tileCount > CanvasTileCapacity)
    {
        return fail("a damaged canvas tile table");
    }

    for(std::uint32_t index = 0; index < tileCount; ++index)
    {
        std::uint32_t low = 0;
        std::uint32_t high = 0;
        std::uint32_t size = 0;

        if(!reader.Word(low) || !reader.Word(high) || !reader.Word(size) || size > bytes.size() - reader.offset)
        {
            return fail("a damaged canvas tile header");
        }

        const std::uint64_t key = static_cast<std::uint64_t>(low) | (static_cast<std::uint64_t>(high) << 32u);
        std::uint32_t plane = 0;
        std::int32_t u = 0;
        std::int32_t v = 0;
        CanvasTileCoordinate(key, plane, u, v);

        if(!level.planes.contains(plane))
        {
            return fail("a canvas tile on a missing plane");
        }

        CanvasTile tile;
        const std::size_t decoded = ZSTD_decompress(tile.texels.data(), TileBytes, bytes.data() + reader.offset, size);
        reader.offset += size;

        if(ZSTD_isError(decoded) || decoded != TileBytes)
        {
            return fail("a damaged canvas tile");
        }

        tile.nonZero = CountNonZero(tile.texels);

        if(!level.tiles.emplace(key, std::move(tile)).second)
        {
            return fail("a canvas tile listed twice");
        }
    }

    if(reader.offset != bytes.size())
    {
        return fail("bytes after the last canvas tile");
    }

    return true;
}
}
