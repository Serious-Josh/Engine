#pragma once

#include "Renderer/Decals/DecalScene.h"
#include "Renderer/Texture.h"
#include "Scene/Accumulation/PaintCanvas.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class DescriptorHeap;
class UploadBuffer;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;

// Paint canvases (2026-12-23, Scene/Accumulation/PaintCanvas.h): the canvas tiles' GPU copy. Each tile is a 512 x 512 RGBA8 texture
// with its full mip chain, drawn as a hidden Accumulation decal (BuildCanvasDecalInstance) in the decal table's canvas range; the
// shared resolve (SurfaceAccumulation.hlsli, DECAL_CANVAS) adds the texture's amounts as the volume's.
//
// The CPU store is authoritative. Apply takes a frame's changes and copies what they need out of the store at once (a new tile's
// texels with every mip, a changed tile's rectangle at each mip, box-filtered on the CPU), so Record needs no store. Record
// creates textures, copies within a per-frame budget (the rest waits, in order), and only then lists a new tile's decal, so no
// frame reads a texture before its first copy. Removed tiles leave the decal table at once and their textures retire behind the
// GPU. Without canvases nothing here runs.
class PaintCanvasTextures
{
public:
    // Bytes copied per frame; a larger change finishes over the next frames.
    static constexpr std::size_t UploadBytesPerFrame = 16u * 1024u * 1024u;

    void Initialize(ID3D12Device* device, DescriptorHeap& resourceHeap);
    // After a GPU drain: every texture released, every tile forgotten (their decals must be gone from the scene too).
    void Shutdown();

    void Apply(const Accumulation::CanvasFrame& frame, const Accumulation::CanvasStore& store);

    // Creates, copies and retires, and lists or removes the tiles' decals in `scene` (before its dirty records are taken).
    void Record(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, DecalScene& scene,
        std::uint64_t lastSubmissionFence, std::uint64_t completedFence);

    // Tiles resident or changes waiting.
    bool HasWork() const
    {
        return !m_tiles.empty() || !m_pending.empty() || !m_pendingRemovals.empty() || !m_retiring.empty();
    }

    std::uint32_t TileCount() const
    {
        return static_cast<std::uint32_t>(m_tiles.size());
    }

private:
    // One mip level's rectangle of a tile, its texels row by row.
    struct Region
    {
        std::uint32_t level = 0;
        std::int32_t x = 0;
        std::int32_t y = 0;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::vector<std::uint32_t> texels;
    };

    // A tile's pending copies: a new tile (create its texture, then list its decal once copied; `instance` is its decal, the
    // texture's descriptor still to fill in) or a change. nextRegion: the copies recorded so far.
    struct Pending
    {
        std::uint64_t key = 0;
        bool create = false;
        DecalInstance instance;
        std::vector<Region> regions;
        std::size_t nextRegion = 0;
    };

    struct Tile
    {
        std::unique_ptr<Texture> texture;
        DecalInstance instance;
        // Listed in the decal table (its first copy recorded and a canvas slot free).
        bool listed = false;
    };

    void QueueRegions(Pending& pending, const Accumulation::CanvasTile& tile, std::int32_t x0, std::int32_t y0, std::int32_t x1,
        std::int32_t y1) const;
    void RemoveTile(std::uint64_t key, DecalScene& scene, std::uint64_t lastSubmissionFence);

    ID3D12Device* m_device = nullptr;
    DescriptorHeap* m_resourceHeap = nullptr;
    std::unordered_map<std::uint64_t, Tile> m_tiles;
    // In arrival order; a removal drops the tile's pending copies.
    std::deque<Pending> m_pending;
    std::vector<std::uint64_t> m_pendingRemovals;
    bool m_pendingReset = false;
    std::deque<std::pair<std::uint64_t, std::unique_ptr<Texture>>> m_retiring;
};
