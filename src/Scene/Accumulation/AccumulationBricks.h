#pragma once

// Decal phase P4 (build/decals/Decal_System_Design.md §7.2, §8, DC4b; brief addendum 2026-12-21): the accumulation volume's
// authoritative copy. A sparse world-space brick volume holds the Surface Accumulation contract's amounts: grime, soot, dust and
// wetness in one RGBA8 page per voxel, and snow depth and ice in an optional second page. Voxels are 6.25 cm (2^-4 m) on the
// engine voxel lattice, bricks 8^3 voxels (50 cm). A brick exists only where an amount is non-zero, and each brick belongs to
// one level (the level holding its centre), which saves, loads and unloads it.
//
// Writers append splats (a sphere of amounts with a falloff). The store applies them in order with integer math, the same math
// the GPU apply pass runs (AccumulationShared.hlsl), so this copy and the GPU pool hold the same bytes. Each frame's changes
// go to the renderer as an AccumulationFrameInput: removed bricks, whole-brick uploads (loads) and the splats per brick to
// replay. Cost follows the splats and the levels that load or unload, never the total brick count.

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Accumulation
{
inline constexpr int VoxelExponent = -4;
inline constexpr float VoxelSize = 0.0625f;
inline constexpr int BrickVoxelsLog2 = 3;
inline constexpr int BrickVoxels = 1 << BrickVoxelsLog2;
inline constexpr int BrickVoxelCount = BrickVoxels * BrickVoxels * BrickVoxels;
inline constexpr float BrickSize = VoxelSize * BrickVoxels;
inline constexpr std::uint32_t PageBytes = BrickVoxelCount * 4u;

// The GPU pool: 64 MB of 2 KB pages, dry and snow pages alike. A few pages stay free for slots still retiring behind the GPU.
inline constexpr std::uint64_t PoolBytes = 64ull * 1024ull * 1024ull;
inline constexpr std::uint32_t PoolPages = static_cast<std::uint32_t>(PoolBytes / PageBytes);
inline constexpr std::uint32_t RetiringPageReserve = 1024u;
inline constexpr std::uint32_t PageCap = PoolPages - RetiringPageReserve;

// Splats a frame takes; later ones that frame are counted and dropped.
inline constexpr std::uint32_t SplatsPerFrame = 16384u;
// A splat's radius is clamped to this (a larger one would touch thousands of bricks).
inline constexpr float MaximumSplatRadius = 4.0f;
// Splat centres and radii are quantized to 1/16 voxel (3.9 mm), so the integer math below is exact everywhere.
inline constexpr int SubVoxelSteps = 16;
// A splat's weight is a fraction of WeightOne.
inline constexpr std::uint32_t WeightOne = 4096u;

enum class Channel : std::uint8_t
{
    Grime,
    Soot,
    Dust,
    Wet,
    Snow,
    Ice
};

inline constexpr std::size_t ChannelCount = 6;

// Add saturates at 255; Max keeps the larger amount (deposits that must not stack); Erase subtracts.
enum class SplatMode : std::uint8_t
{
    Add,
    Max,
    Erase
};

// A sphere of amounts: amounts[Channel] (0-255; wetness 255 = 2, so values above 127 are standing water; snow 255 = 25 cm)
// at the centre, falling off to 0 at the radius. hardness (0-255) widens the full-strength core.
struct Splat
{
    std::array<float, 3> position = {};
    float radius = 0.0f;
    std::array<std::uint8_t, ChannelCount> amounts = {};
    std::uint8_t hardness = 0;
    SplatMode mode = SplatMode::Add;
};

// The splat both copies read (AccumulationShared.hlsli GPUAccumulationSplat): centre and radius in 1/16 voxels, the dry and
// snow amounts packed as RGBA8, the hardness and the mode.
struct QuantizedSplat
{
    std::int32_t center[3] = {};
    std::uint32_t radius = 0;
    std::uint32_t dryAmounts = 0;
    std::uint32_t snowAmounts = 0;
    std::uint32_t hardness = 0;
    std::uint32_t mode = 0;
};

static_assert(sizeof(QuantizedSplat) == 32);

// False for a splat that changes nothing (no amount, a non-finite value or no radius).
bool Quantize(const Splat& splat, QuantizedSplat& quantized);
// The splat's weight (0 to WeightOne) at the centre of voxel (x, y, z).
std::uint32_t VoxelWeight(const QuantizedSplat& splat, std::int32_t x, std::int32_t y, std::int32_t z);
// One packed RGBA8 voxel after a splat of `amounts` at `weight`.
std::uint32_t ApplyToVoxel(std::uint32_t voxel, std::uint32_t amounts, std::uint32_t weight, SplatMode mode);
// The voxels a splat can touch: [low, high] inclusive, in voxel coordinates.
void SplatVoxelBounds(const QuantizedSplat& splat, std::array<std::int32_t, 3>& low, std::array<std::int32_t, 3>& high);

// A brick's key: its lattice coordinate packed as the decal cell keys are (DecalCellHash::PackKey), so the GPU hash shares
// their hashing. False outside the lattice's range.
bool BrickKey(std::int32_t x, std::int32_t y, std::int32_t z, std::uint64_t& key);
void BrickCoordinate(std::uint64_t key, std::int32_t& x, std::int32_t& y, std::int32_t& z);

using Page = std::array<std::uint32_t, BrickVoxelCount>;

struct Brick
{
    Page dry = {};
    // Snow and ice; absent while both are zero everywhere in the brick.
    std::unique_ptr<Page> snow;
};

// A level's bricks, as saved and loaded.
using BrickSet = std::unordered_map<std::uint64_t, Brick>;

class CanvasStore;

// Paint canvases (PaintCanvas.h): a frame's tile changes. Removed tiles go first, then added ones (uploaded whole from the store),
// then the changed rectangles of tiles the renderer already has ([x0, x1) x [y0, y1) of level 0). A key may be both removed and
// added (replaced).
struct CanvasFrame
{
    bool reset = false;
    std::vector<std::uint64_t> removed;
    std::vector<std::uint64_t> added;

    struct Rectangle
    {
        std::uint64_t key = 0;
        std::int32_t x0 = 0;
        std::int32_t y0 = 0;
        std::int32_t x1 = 0;
        std::int32_t y1 = 0;
    };
    std::vector<Rectangle> dirty;

    bool Empty() const
    {
        return !reset && removed.empty() && added.empty() && dirty.empty();
    }
};

// What the renderer applies this frame (Renderer::SetSceneAccumulation), in this order: removals, uploads, then the splat
// jobs. A key appears in at most one of removed and uploads.
struct FrameInput
{
    // Every brick is gone (a new scene); the rest of the input then starts from empty.
    bool reset = false;
    // Bricks gone, both pages.
    std::vector<std::uint64_t> removed;
    // Bricks that keep their dry page but lost their snow page.
    std::vector<std::uint64_t> snowRemoved;

    // Bricks to upload whole from the store (Store::Find): new, loaded, or given a snow page this frame.
    std::vector<std::uint64_t> uploads;

    // The splats of this frame, and per touched brick the ones to replay on it, in order.
    std::vector<QuantizedSplat> splats;

    // Bricks that already had their pages before this frame and keep them replay the frame's splats on the GPU; a brick (or a
    // snow page) new this frame is uploaded whole instead, so the GPU allocates nothing itself.
    struct Job
    {
        std::uint64_t key = 0;
        // The splats also change the brick's snow page.
        bool hasSnow = false;
        std::uint32_t firstSplat = 0;
        std::uint32_t splatCount = 0;
    };
    std::vector<Job> jobs;
    // Indices into splats, grouped by job.
    std::vector<std::uint32_t> jobSplats;

    // Paint canvases: this frame's tile changes and the store holding their texels (valid during SetSceneAccumulation).
    CanvasFrame canvases;
    const CanvasStore* canvasStore = nullptr;

    bool Empty() const
    {
        return !reset && removed.empty() && snowRemoved.empty() && uploads.empty() && jobs.empty() && canvases.Empty();
    }
};

class Store
{
public:
    // The level owning a point (a brick's centre); nullopt: no resident level holds it, and the splat skips that brick.
    using OwnerOf = std::function<std::optional<std::uint32_t>(const std::array<float, 3>&)>;

    struct Statistics
    {
        std::uint32_t bricks = 0;
        std::uint32_t snowPages = 0;
        // This frame (TakeFrame resets them): splats applied, past the frame cap, or that touched only non-resident bricks
        // or a full pool.
        std::uint32_t splatsApplied = 0;
        std::uint32_t splatsOverflowed = 0;
        std::uint32_t bricksDropped = 0;
    };

    // Applies splats in order. Bricks are created where an amount turns non-zero (owned by OwnerOf at their centre) and removed
    // where every amount returns to zero.
    void Apply(std::span<const Splat> splats, const OwnerOf& ownerOf);

    // A level's bricks arrive (load) or leave (unload); the renderer gets them whole, or their removal.
    void InsertOwner(std::uint32_t owner, BrickSet bricks);
    void RemoveOwner(std::uint32_t owner);
    // Every brick gone.
    void Clear();

    // The amounts at a point, trilinear between voxel centres as the shaders read them (0-1; wetness 0-2, snow 0-1 = 0-25 cm).
    std::array<float, ChannelCount> Read(const std::array<float, 3>& position) const;

    // A copy of a level's bricks (saving, the stand-in bake); and its brick count.
    BrickSet CopyOwner(std::uint32_t owner) const;
    // The Editor brush's undo: the bricks splats can touch (sorted keys), a copy of those of them that exist, and putting a
    // copy back (keys absent from `bricks` are removed). Each costs what the stroke touched, not the level's brick count.
    static std::vector<std::uint64_t> KeysTouchedBy(std::span<const Splat> splats);
    BrickSet CopyBricks(std::span<const std::uint64_t> keys) const;
    void ReplaceBricks(std::uint32_t owner, std::span<const std::uint64_t> keys, const BrickSet& bricks);
    std::size_t OwnerBrickCount(std::uint32_t owner) const;
    // The levels holding bricks.
    std::vector<std::uint32_t> Owners() const;
    // A brick's pages, or null.
    const Brick* Find(std::uint64_t key) const
    {
        return FindBrick(key);
    }
    bool HasBricks() const
    {
        return !m_bricks.empty();
    }

    // The renderer's changes since the last call.
    void TakeFrame(FrameInput& frame);
    // Statistics, including this frame's counters (reset by TakeFrame).
    Statistics GetStatistics() const;

    // A level's bricks as bytes (saved per Local Level; run-length coded words), and back. Decode refuses damaged input.
    // Paint canvases (2026-12-23): a level with canvases is written as version 2, the bricks followed by `canvasSection`
    // (CanvasStore::Encode); without them, as version 1 (readable by older builds). Decode hands a version 2 file's canvas
    // section to `canvasSection` (empty for version 1; ignored when null).
    static std::vector<std::byte> Encode(const BrickSet& bricks, std::span<const std::byte> canvasSection = {});
    static bool Decode(std::span<const std::byte> bytes, BrickSet& bricks, std::string* error = nullptr,
        std::span<const std::byte>* canvasSection = nullptr);

private:
    // A brick a splat touched this frame: whether the GPU had its pages before the frame, and the splats to replay.
    struct Touched
    {
        bool hadDry = false;
        bool hadSnow = false;
        std::vector<std::uint32_t> splats;
    };

    const Brick* FindBrick(std::uint64_t key) const;
    std::uint32_t VoxelAt(std::int32_t x, std::int32_t y, std::int32_t z, bool snow) const;
    void ApplyOne(const QuantizedSplat& splat, std::uint32_t splatIndex, const OwnerOf& ownerOf);
    void EraseBrick(std::uint64_t key);
    static bool PageEmpty(const Page& page);
    std::uint32_t PageCount() const
    {
        return static_cast<std::uint32_t>(m_bricks.size()) + m_snowPages;
    }

    std::unordered_map<std::uint64_t, Brick> m_bricks;
    std::unordered_map<std::uint64_t, std::uint32_t> m_ownerOf;
    std::map<std::uint32_t, std::unordered_set<std::uint64_t>> m_byOwner;
    std::uint32_t m_snowPages = 0;

    // This frame's renderer changes (TakeFrame).
    bool m_reset = false;
    std::unordered_set<std::uint64_t> m_removed;
    std::unordered_set<std::uint64_t> m_snowRemoved;
    std::unordered_set<std::uint64_t> m_uploads;
    std::vector<QuantizedSplat> m_frameSplats;
    // Touched bricks in first-touch order (the jobs' order), and their splats.
    std::vector<std::uint64_t> m_touchedOrder;
    std::unordered_map<std::uint64_t, Touched> m_touched;
    std::uint32_t m_splatsApplied = 0;
    std::uint32_t m_splatsOverflowed = 0;
    std::uint32_t m_bricksDropped = 0;
};
}
