#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/Buffer.h"
#include "Renderer/DepthBuffer.h"

#include <array>
#include <cstdint>
#include <vector>

class DescriptorHeap;
class UploadBuffer;
struct GPULight;
struct SceneLightTable;

// Ray Tracing mode L2c (R-30, Legacy_Lighting_Assessment.md §6.1): shadow maps for point and spot Lights, the Metro Exodus
// Enhanced recipe's local-light shadows. L9: one 8192 x 4096 D32 atlas in three bands of tiles: 32 of 512², 128 of 256² and
// 1024 of 128². A spot takes one tile, a point (or a spot wider than 120°) six cube faces. Each frame the strongest Lights
// reaching the view (luminance over squared distance from the camera) get tiles, the strongest in the largest band with room,
// up to MaximumLights (256, Metro's count of shadowed Lights lighting the GI; ENGINE_RT_SHADOW_LIGHTS lowers it); the rest stay
// unshadowed. Tiles are cached: a face is redrawn only when its Light is new or changed, or when a caster moves inside the
// Light's range, within FaceBudget per frame (in 128² face units: a 512² face costs 4); a Light shows its shadow once all its
// faces are drawn, and a dirty one keeps its previous faces until redrawn. A cached Light keeps its band while that band has
// room; it moves up only when it would now get a band two sizes larger. The composite reads the data buffer through the
// Light map; ray hits read the world grid (L9, Metro's world-space Light clusters): cells of CellSize metres about the camera,
// each listing up to CellLightCapacity point and spot Lights whose range reaches it, brightest first. Hits light with them as
// pixels do: through a Light's shadow map when it has one, unshadowed otherwise (L9b; shadowed-only hits left reflections of
// rooms lit by many Lights black).
class LocalShadowAtlas
{
public:
    static constexpr std::uint32_t AtlasWidth = 8192;
    static constexpr std::uint32_t AtlasHeight = 4096;
    // The bands: tile size, first row (texels), tiles per row and rows. Band 0 holds the strongest Lights.
    static constexpr std::uint32_t BandCount = 3;
    static constexpr std::uint32_t BandTileSize[BandCount] = {512, 256, 128};
    static constexpr std::uint32_t BandTop[BandCount] = {0, 1024, 2048};
    static constexpr std::uint32_t BandTiles[BandCount] = {32, 128, 1024};
    static constexpr std::uint32_t BandFirstTile[BandCount] = {0, 32, 160};
    static constexpr std::uint32_t TileCount = 1184;
    static constexpr std::uint32_t MaximumLights = 256;
    // Faces drawn per frame, in 128² units (24 faces of 512², as L2c's budget).
    static constexpr std::uint32_t FaceBudget = 96;
    // Texels of border each tile's frustum is widened by, so the composite's filter never reads a neighbouring tile.
    static constexpr std::uint32_t BorderTexels = 2;

    // L3: the frame's shadow data, shared by the composite and every ray-hit shader (ShadowData.hlsli). Raw buffer, bytes:
    // the sun header (SunHeaderBytes): the cascades' view-projections (4 x 64), map descriptor indices (uint4), world texel
    // sizes (float4), depth ranges (float4) and {cascade count, map resolution, shadowed Light count, atlas descriptor};
    // per tile its view-projection (64) and {atlas u, atlas v, unused, world texel per metre} (16); per shadowed Light its
    // six tile indices, face count and table index (32); then per table Light the index of its shadowed Light, or
    // 0xFFFFFFFF. Must match ShadowData.hlsli.
    static constexpr std::uint32_t SunHeaderBytes = 320;
    static constexpr std::uint32_t TileRecordOffset = SunHeaderBytes;
    static constexpr std::uint32_t TileRecordBytes = 80;
    static constexpr std::uint32_t LightRecordBytes = 32;
    static constexpr std::uint32_t LightRecordOffset = TileRecordOffset + TileCount * TileRecordBytes;
    static constexpr std::uint32_t LightMapOffset = LightRecordOffset + MaximumLights * LightRecordBytes;
    // Table Lights past this index are never shadowed.
    static constexpr std::uint32_t LightMapCapacity = 65536;
    // L9 world grid, after the Light map: a header {origin (the grid's minimum corner), cell size} {cells x, y, z, capacity},
    // a byte per cell (its count), then per cell CellLightCapacity 16-bit table indices. The grid recentres on the camera only
    // when it comes within GridRecentreMargin cells of an edge; it is rebuilt then and when the Lights change.
    // Must match ShadowData.hlsli.
    static constexpr std::uint32_t GridCellsX = 32;
    static constexpr std::uint32_t GridCellsY = 16;
    static constexpr std::uint32_t GridCellsZ = 32;
    static constexpr std::uint32_t GridCellCount = GridCellsX * GridCellsY * GridCellsZ;
    static constexpr float CellSize = 4.0f;
    static constexpr std::uint32_t CellLightCapacity = 64;
    static constexpr int GridRecentreMargin = 4;
    static constexpr std::uint32_t GridHeaderOffset = LightMapOffset + LightMapCapacity * 4u;
    static constexpr std::uint32_t GridCountOffset = GridHeaderOffset + 32u;
    static constexpr std::uint32_t GridListOffset = GridCountOffset + GridCellCount;
    static constexpr std::uint32_t DataBytes = GridListOffset + GridCellCount * CellLightCapacity * 2u;

    // A tile's rectangle in the atlas (texels).
    struct TileRect
    {
        std::uint32_t x = 0;
        std::uint32_t y = 0;
        std::uint32_t size = 0;
    };

    static TileRect GetTileRect(std::uint32_t tile) noexcept;

    struct Bounds
    {
        float min[3] = {};
        float max[3] = {};
    };

    // The sun's cascades for the header (cascadeCount 0: none this frame).
    struct SunCascades
    {
        Matrix4 viewProjection[4];
        std::uint32_t mapIndex[4] = {};
        float texelWorldSize[4] = {};
        float depthRange[4] = {};
        std::uint32_t cascadeCount = 0;
        std::uint32_t resolution = 0;
    };

    struct FaceDraw
    {
        std::uint32_t tile = 0;
        Matrix4 viewProjection;
    };

    // The data buffer (every Ray Tracing frame) and the atlas (once the scene has point or spot Lights).
    bool EnsureData(ID3D12Device* device, DescriptorHeap& resourceHeap);
    bool EnsureAtlas(ID3D12Device* device, DescriptorHeap& dsvHeap, DescriptorHeap& resourceHeap);
    bool HasData() const noexcept { return m_dataBytes != 0; }
    bool HasAtlas() const noexcept { return m_atlasCreated; }
    // The atlas, the data buffer and the cache.
    void Release();

    // Chooses this frame's shadowed Lights, assigns their tiles and lists the faces to draw now (within FaceBudget).
    // changed: world bounds of casters that moved since the last frame (before and after); invalidateAll redraws every face.
    void Plan(const SceneLightTable& table, const Matrix4& cameraViewProjection, const Vector3& cameraPosition,
        const std::vector<Bounds>& changed, bool invalidateAll, std::vector<FaceDraw>& draws);
    // Uploads this frame's data (after the planned faces were drawn), and the world grid about cameraPosition when it or the
    // shadowed Lights changed. False: no consumer may read it this frame.
    bool Publish(ID3D12GraphicsCommandList* commandList, UploadBuffer& upload, const SceneLightTable& table,
        const Vector3& cameraPosition, const SunCascades& sun);

    DepthBuffer& GetAtlas() { return m_atlas; }
    std::uint32_t GetDataIndex() const { return m_data.GetDescriptorIndex(); }
    std::uint32_t GetShadowedLightCount() const noexcept { return m_publishedLights; }

private:
    struct Entry
    {
        std::uint64_t key = 0;
        Vector3 position;
        float range = 0.0f;
        std::uint32_t faces = 0;
        std::uint32_t band = 0;
        std::array<std::uint32_t, 6> tiles{};
        std::array<Matrix4, 6> viewProjection{};
        float texelPerMetre = 0.0f;
        // Faces drawn since the Light got its tiles, and faces waiting for a redraw.
        std::uint32_t drawnMask = 0;
        std::uint32_t pendingMask = 0;
        // This frame's table index (UINT32_MAX: not chosen this frame) and score.
        std::uint32_t lightIndex = UINT32_MAX;
        float score = 0.0f;
        std::uint64_t lastFrame = 0;
    };

    static bool BuildEntry(const GPULight& light, std::uint32_t band, Entry& entry);
    // Fills m_gridCounts / m_gridLists with the table's point and spot Lights (brightest first) about origin (in cells).
    void BuildGrid(const SceneLightTable& table, const int (&origin)[3]);

    DepthBuffer m_atlas;
    Buffer m_data;
    std::uint32_t m_dataBytes = 0;
    bool m_atlasCreated = false;
    std::vector<Entry> m_entries;
    std::uint64_t m_frame = 0;
    std::uint32_t m_publishedLights = 0;
    std::uint32_t m_maximumLights = MaximumLights;
    std::vector<std::uint8_t> m_staging;
    // The world grid: its cell origin (in cells) and the Lights it was built for (a hash); rebuilt and uploaded on change.
    std::vector<std::uint8_t> m_gridCounts;
    std::vector<std::uint16_t> m_gridLists;
    int m_gridOrigin[3] = {INT32_MIN, INT32_MIN, INT32_MIN};
    std::uint64_t m_gridLightHash = 0;
    bool m_gridUploaded = false;
};
