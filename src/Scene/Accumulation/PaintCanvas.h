#pragma once

// Paint canvases (2026-12-23): fine accumulation paint on surfaces. The accumulation volume (AccumulationBricks.h) stores paint in
// 6.25 cm voxels, too coarse for leaks and streaks, and a voxel reaches through a thin pane to its other face. A canvas holds the
// paint of a surface plane in its own texture instead: square 1 m tiles of 512 x 512 texels (about 2 mm), each texel the dry
// page's RGBA8 amounts (grime, soot, dust, wetness) in the volume's units, so canvas paint and volume paint look the same. Snow
// and ice stay in the volume.
//
// A tile is drawn as a hidden Accumulation decal (Renderer PaintCanvasTextures): a box 1 m across and 2 cm deep on its plane,
// +Z along the plane's normal, so it never projects through to a pane's far side or onto what lies behind. Tiles exist only where
// paint is; each belongs to the level holding its centre and is saved in that level's accumulation file, as bricks are.
//
// A dab picks its plane once, at its surface point: an existing plane whose normal is within CanvasPlaneAngleDegrees and that
// passes within CanvasPlaneDistance of the point, otherwise a new one through the point. A plane's tiles are a grid of 1 m cells
// in its own coordinates, so neighbouring dabs share tiles; a dab across a tile edge writes into every tile it reaches. Each
// sample is a splat (the volume's falloff, hardness and modes, integer amounts) evaluated at the texel centres on the plane.

#include "Scene/Accumulation/AccumulationBricks.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Accumulation
{
inline constexpr float CanvasTileSize = 1.0f;
inline constexpr int CanvasTexelsLog2 = 9;
inline constexpr int CanvasTexels = 1 << CanvasTexelsLog2;
inline constexpr std::size_t CanvasTexelCount = static_cast<std::size_t>(CanvasTexels) * CanvasTexels;
inline constexpr float CanvasTexelSize = CanvasTileSize / CanvasTexels;
// 512 down to 1.
inline constexpr std::uint32_t CanvasMipCount = CanvasTexelsLog2 + 1;
// The tile's box reaches this far to each side of its plane.
inline constexpr float CanvasHalfDepth = 0.01f;
// Tiles resident at once: the decal table's canvas range (DecalLimits::CanvasCapacity).
inline constexpr std::uint32_t CanvasTileCapacity = 1024u;
// A dab reuses a plane whose normal is within this angle of its own and that passes this close to its point.
inline constexpr float CanvasPlaneAngleDegrees = 10.0f;
inline constexpr float CanvasPlaneDistance = 0.01f;
// The brush's Auto storage: strokes narrower than this go to canvases, wider ones to the volume.
inline constexpr float CanvasRoutingRadius = 0.25f;
// The smallest dab a canvas takes (about one texel).
inline constexpr float CanvasMinimumRadius = 0.002f;
// Tile keys: the plane's id (24 bits) and the tile's cell on the plane (20 bits each, biased).
inline constexpr std::int32_t CanvasCellBias = 1 << 19;
inline constexpr std::uint32_t CanvasPlaneLimit = 1u << 24u;

// A plane: points p with dot(normal, p) == offset. tangent and bitangent are its unit axes (the texture's U and V up); a point's
// plane coordinates are (dot(tangent, p), dot(bitangent, p)), and tile (u, v) covers [u, u + 1) x [v, v + 1) of them.
struct CanvasPlane
{
    std::array<float, 3> normal = {0.0f, 0.0f, 1.0f};
    std::array<float, 3> tangent = {1.0f, 0.0f, 0.0f};
    std::array<float, 3> bitangent = {0.0f, 1.0f, 0.0f};
    float offset = 0.0f;

    bool operator==(const CanvasPlane&) const = default;
};

// The plane through `point` facing `normal` (normalized); its axes follow from the normal alone (tangent horizontal on walls,
// world X on floors). False for a degenerate normal.
bool MakeCanvasPlane(const std::array<float, 3>& point, const std::array<float, 3>& normal, CanvasPlane& plane);

bool CanvasTileKey(std::uint32_t plane, std::int32_t u, std::int32_t v, std::uint64_t& key);
void CanvasTileCoordinate(std::uint64_t key, std::uint32_t& plane, std::int32_t& u, std::int32_t& v);

// One tile's texels, row 0 at the top (the plane's V decreases down the rows), packed as the volume's dry page (R grime, G soot,
// B dust, A wetness; wetness 255 = 2). nonZero counts texels holding any amount.
struct CanvasTile
{
    std::vector<std::uint32_t> texels = std::vector<std::uint32_t>(CanvasTexelCount, 0u);
    std::uint32_t nonZero = 0;
};

using CanvasTileSet = std::unordered_map<std::uint64_t, CanvasTile>;

// A level's canvases as saved and loaded: its tiles and the planes they lie on.
struct CanvasLevel
{
    std::map<std::uint32_t, CanvasPlane> planes;
    CanvasTileSet tiles;
};

// One brush sample on a canvas: the splat, and the dab's surface point and normal that pick its plane (every sample of a dab
// shares them).
struct CanvasDab
{
    Splat splat;
    std::array<float, 3> point = {};
    std::array<float, 3> normal = {0.0f, 0.0f, 1.0f};
};

// The Editor brush's undo: the tiles a stroke touched (in first-touch order) and a copy of those that existed before.
struct CanvasSnapshot
{
    std::vector<std::uint64_t> keys;
    std::unordered_set<std::uint64_t> seen;
    CanvasTileSet before;
};

// The weight (0 to WeightOne) of a splat at a point `distanceSquared` from its centre: the volume's falloff (VoxelWeight) without
// its quantization, so a 2 mm dab keeps its shape.
std::uint32_t CanvasWeight(float distanceSquared, float radius, std::uint8_t hardness);

class CanvasStore
{
public:
    using OwnerOf = Store::OwnerOf;

    struct Statistics
    {
        std::uint32_t tiles = 0;
        std::uint32_t planes = 0;
        // This frame (TakeFrame resets them): dabs applied, and tiles not created (no resident level, or the cap reached).
        std::uint32_t dabsApplied = 0;
        std::uint32_t tilesDropped = 0;
    };

    // Applies the dabs in order. Painting dabs may create planes and tiles (owned by OwnerOf at the tile's centre); erasing dabs
    // only change the tiles they reach on every matching plane, and tiles that empty are removed. A snapshot receives each tile
    // before this store first changes it while the snapshot is passed.
    void Apply(std::span<const CanvasDab> dabs, const OwnerOf& ownerOf, CanvasSnapshot* snapshot = nullptr);

    // A level's canvases arrive (its planes get new ids here, so levels saved apart never collide) or leave.
    void InsertOwner(std::uint32_t owner, CanvasLevel level);
    void RemoveOwner(std::uint32_t owner);
    void Clear();

    // A level's tiles with the planes they use (saving); copies of tiles, and putting copies back (keys absent from `tiles` are
    // removed; the keys' planes must still exist, which they do: planes stay until Clear).
    CanvasLevel CopyOwner(std::uint32_t owner) const;
    CanvasTileSet CopyTiles(std::span<const std::uint64_t> keys) const;
    void ReplaceTiles(std::uint32_t owner, std::span<const std::uint64_t> keys, const CanvasTileSet& tiles);
    std::size_t OwnerTileCount(std::uint32_t owner) const;

    const CanvasTile* Find(std::uint64_t key) const;
    const CanvasPlane* FindPlane(std::uint32_t id) const;
    bool HasTiles() const
    {
        return !m_tiles.empty();
    }

    // The tile's box: its centre on the plane and the plane's axes.
    bool TileFrame(std::uint64_t key, std::array<float, 3>& centre, CanvasPlane& plane) const;
    // The amounts (0-1, wetness 0-2) at a point of a plane matching `normal` (nearest texel; tests and tools).
    std::array<float, 4> Read(const std::array<float, 3>& position, const std::array<float, 3>& normal) const;

    // The renderer's changes since the last call (into frame.canvases).
    void TakeFrame(CanvasFrame& frame);
    Statistics GetStatistics() const;

    // A mip level's texels over [x0, x1) x [y0, y1) of that level (box average of level 0, rounded), row by row.
    static void MipTexels(const CanvasTile& tile, std::uint32_t level, std::int32_t x0, std::int32_t y0, std::int32_t x1,
        std::int32_t y1, std::vector<std::uint32_t>& texels);

    // A level's canvases as bytes (zstd-compressed tiles; empty tiles are not written), and back. Decode refuses damaged input.
    static std::vector<std::byte> Encode(const CanvasLevel& level);
    static bool Decode(std::span<const std::byte> bytes, CanvasLevel& level, std::string* error = nullptr);

private:
    // The plane a painting dab uses (created when none matches; nullopt when the plane table is full or the normal degenerate).
    std::optional<std::uint32_t> PlaneFor(const std::array<float, 3>& point, const std::array<float, 3>& normal, bool create);
    // Every plane an erasing dab reaches.
    std::vector<std::uint32_t> PlanesMatching(const std::array<float, 3>& point, const std::array<float, 3>& normal) const;
    void ApplySample(std::uint32_t planeID, const CanvasPlane& plane, const QuantizedSplat& amounts, const Splat& splat,
        const OwnerOf& ownerOf, CanvasSnapshot* snapshot, std::vector<std::uint64_t>& touched);
    CanvasTile* TileForWrite(std::uint64_t key, bool create, const OwnerOf& ownerOf, CanvasSnapshot* snapshot);
    void EraseTile(std::uint64_t key);
    void MarkDirty(std::uint64_t key, std::int32_t x0, std::int32_t y0, std::int32_t x1, std::int32_t y1);
    void MarkAdded(std::uint64_t key);

    std::map<std::uint32_t, CanvasPlane> m_planes;
    std::uint32_t m_nextPlane = 1;
    std::unordered_map<std::uint64_t, CanvasTile> m_tiles;
    std::unordered_map<std::uint64_t, std::uint32_t> m_ownerOf;
    std::map<std::uint32_t, std::unordered_set<std::uint64_t>> m_byOwner;

    bool m_reset = false;
    std::unordered_set<std::uint64_t> m_removed;
    std::unordered_set<std::uint64_t> m_added;
    std::unordered_map<std::uint64_t, std::array<std::int32_t, 4>> m_dirty;
    std::uint32_t m_dabsApplied = 0;
    std::uint32_t m_tilesDropped = 0;
};
}
