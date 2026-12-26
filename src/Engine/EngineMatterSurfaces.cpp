#include "Engine/Engine.h"

#include "Renderer/Matter/MatterReference.h"
#include "Scene/Accumulation/PaintCanvas.h"

#include <algorithm>
#include <cmath>

// Matter MP4 (build/matter design §9, §19.3-19.5): what the particles leave on surfaces. The GPU writes records (MatterSurfaceAppend:
// deposit splats, lift and bead erasures, canvas dabs) that come back two or three frames later; here they become changes to the
// authoritative accumulation store (FileSceneRuntime), only while an accumulation session runs (Play, a packaged game), so the
// session's end takes them away again. Impact marks go through the decal spawn queue (SpawnQueuedDecals) with the templates
// registered here.

namespace
{
    // The record's amounts as the store's six channels (dry page RGBA: grime, soot, dust, wet; snow page RG: snow, ice).
    Accumulation::Splat RecordSplat(const MatterSurfaceRecordGpu& record)
    {
        Accumulation::Splat splat;
        splat.position = {record.position[0], record.position[1], record.position[2]};
        splat.radius = record.radius;

        for(std::size_t channel = 0; channel < 4; ++channel)
        {
            splat.amounts[channel] = static_cast<std::uint8_t>((record.dry >> (channel * 8u)) & 0xFFu);
        }

        splat.amounts[4] = static_cast<std::uint8_t>(record.snow & 0xFFu);
        splat.amounts[5] = static_cast<std::uint8_t>((record.snow >> 8u) & 0xFFu);
        splat.hardness = static_cast<std::uint8_t>(record.control & MatterSurfaceRecord::HardnessMask);
        const std::uint32_t mode = (record.control >> MatterSurfaceRecord::ModeShift) & MatterSurfaceRecord::ModeMask;
        splat.mode = mode == 2u ? Accumulation::SplatMode::Erase : mode == 1u ? Accumulation::SplatMode::Max :
            Accumulation::SplatMode::Add;
        return splat;
    }

    // Matter.hlsli MatterPackRecordNormal: octahedral, snorm16 x 2.
    std::array<float, 3> RecordNormal(std::uint32_t packed)
    {
        const float x = static_cast<float>(static_cast<std::int16_t>(packed & 0xFFFFu)) / 32767.0f;
        const float y = static_cast<float>(static_cast<std::int16_t>(packed >> 16u)) / 32767.0f;
        std::array<float, 3> n = {x, y, 1.0f - std::fabs(x) - std::fabs(y)};

        if(n[2] < 0.0f)
        {
            const float ox = (1.0f - std::fabs(y)) * (x >= 0.0f ? 1.0f : -1.0f);
            const float oy = (1.0f - std::fabs(x)) * (y >= 0.0f ? 1.0f : -1.0f);
            n[0] = ox;
            n[1] = oy;
        }

        const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        return length > 1.0e-6f ? std::array<float, 3>{n[0] / length, n[1] / length, n[2] / length} :
            std::array<float, 3>{0.0f, 0.0f, 1.0f};
    }
}

void Engine::RegisterMatterMarks(MatterFrameInput& frame)
{
    for(MatterSubstanceMark& mark : frame.marks)
    {
        if(mark.decalMaterial.empty())
        {
            continue;
        }

        const auto key = std::make_pair(mark.decalMaterial, mark.lifetime);
        auto found = m_matterMarkTemplates.find(key);

        if(found == m_matterMarkTemplates.end())
        {
            FileSceneRuntime::RuntimeDecalSpawn base;
            base.material = mark.decalMaterial;
            base.lifetime = mark.lifetime;
            base.fadeSeconds = mark.lifetime > 0.0f ? (std::min)(2.0f, 0.25f * mark.lifetime) : 1.0f;
            found = m_matterMarkTemplates.emplace(key, RegisterDecalSpawnTemplate(base)).first;
        }

        mark.templateID = found->second;
    }
}

void Engine::EvictMatterCanvasTile(FileSceneRuntime& runtime, std::vector<Accumulation::Splat>& splats)
{
    const std::uint64_t key = m_matterCanvases.owned.front();
    m_matterCanvases.owned.pop_front();
    m_matterCanvases.known.erase(key);
    Accumulation::CanvasStore& canvases = runtime.GetCanvases();
    const Accumulation::CanvasTile* tile = canvases.Find(key);
    std::array<float, 3> centre{};
    Accumulation::CanvasPlane plane;

    if(!tile || !canvases.TileFrame(key, centre, plane))
    {
        return;
    }

    // Its paint goes into the volume first: each 32 x 32 texel block (one 6.25 cm voxel) as one splat of the block's mean.
    constexpr int Block = 32;
    constexpr int Blocks = Accumulation::CanvasTexels / Block;

    for(int by = 0; by < Blocks; ++by)
    {
        for(int bx = 0; bx < Blocks; ++bx)
        {
            std::uint32_t sums[4] = {};

            for(int y = by * Block; y < (by + 1) * Block; ++y)
            {
                const std::uint32_t* row = tile->texels.data() + static_cast<std::size_t>(y) * Accumulation::CanvasTexels;

                for(int x = bx * Block; x < (bx + 1) * Block; ++x)
                {
                    const std::uint32_t texel = row[x];

                    for(int channel = 0; channel < 4; ++channel)
                    {
                        sums[channel] += (texel >> (channel * 8)) & 0xFFu;
                    }
                }
            }

            Accumulation::Splat splat;
            bool any = false;

            for(int channel = 0; channel < 4; ++channel)
            {
                const std::uint32_t mean = (sums[channel] + Block * Block / 2) / (Block * Block);
                splat.amounts[channel] = static_cast<std::uint8_t>((std::min)(mean, 255u));
                any = any || mean > 0u;
            }

            if(!any)
            {
                continue;
            }

            // Row 0 is the tile's top (the plane's V decreases down the rows).
            const float du = (static_cast<float>(bx * Block) + 0.5f * Block) / Accumulation::CanvasTexels - 0.5f;
            const float dv = 0.5f - (static_cast<float>(by * Block) + 0.5f * Block) / Accumulation::CanvasTexels;

            for(int axis = 0; axis < 3; ++axis)
            {
                splat.position[axis] = centre[axis] + plane.tangent[axis] * du + plane.bitangent[axis] * dv;
            }

            splat.radius = Accumulation::VoxelSize;
            splat.hardness = 255;
            splat.mode = Accumulation::SplatMode::Add;
            splats.push_back(splat);
        }
    }

    const Accumulation::CanvasTileSet none;
    canvases.ReplaceTiles(0u, std::span<const std::uint64_t>(&key, 1), none);
}

void Engine::ApplyMatterSurfaces(FileSceneRuntime& runtime)
{
    m_renderer.TakeMatterSurfaceRecords(m_matterSurfaceRecords);
    const bool session = runtime.HasAccumulationSession();

    // A session's end takes back what it painted (EndAccumulationSession), so the canvas bookkeeping starts over with each.
    if(session != m_matterCanvases.session)
    {
        m_matterCanvases = MatterCanvasState{};
        m_matterCanvases.session = session;
    }

    if(!session || m_matterSurfaceRecords.empty())
    {
        m_matterSurfaceRecords.clear();
        return;
    }

    std::vector<Accumulation::Splat> splats;
    std::vector<Accumulation::CanvasDab> dabs;
    splats.reserve(m_matterSurfaceRecords.size());

    for(const MatterSurfaceRecordGpu& record : m_matterSurfaceRecords)
    {
        if(!std::isfinite(record.position[0]) || !std::isfinite(record.position[1]) || !std::isfinite(record.position[2]) ||
            !(record.radius > 0.0f))
        {
            continue;
        }

        if((record.control & MatterSurfaceRecord::Canvas) != 0u)
        {
            Accumulation::CanvasDab dab;
            dab.splat = RecordSplat(record);
            dab.splat.radius = (std::max)(dab.splat.radius, Accumulation::CanvasMinimumRadius);
            dab.point = dab.splat.position;
            dab.normal = RecordNormal(record.normal);
            dabs.push_back(dab);
            continue;
        }

        splats.push_back(RecordSplat(record));
    }

    m_matterSurfaceRecords.clear();

    // Canvas dabs one at a time: a dab that would need a tile past this frame's allowance (or with none free) goes to the volume.
    // The snapshot only names the tiles each dab touches (tiles already known are marked seen, so no tile is copied twice).
    if(!dabs.empty())
    {
        Accumulation::CanvasStore& canvases = runtime.GetCanvases();
        std::uint32_t newTiles = 0;
        bool refused = false;
        const Accumulation::CanvasStore::OwnerOf ownerOf = [&](const std::array<float, 3>& centre) -> std::optional<std::uint32_t>
        {
            if(newTiles >= MatterReference::CanvasTilesPerFrame)
            {
                refused = true;
                return std::nullopt;
            }

            const std::optional<std::uint32_t> owner = AccumulationOwnerAt(runtime, centre);

            if(owner && runtime.IsAccumulationLoaded(*owner))
            {
                ++newTiles;
                return owner;
            }

            refused = true;
            return std::nullopt;
        };
        Accumulation::CanvasSnapshot snapshot;
        snapshot.seen = m_matterCanvases.known;

        for(const Accumulation::CanvasDab& dab : dabs)
        {
            const std::size_t first = snapshot.keys.size();
            const std::uint32_t dropped = canvases.GetStatistics().tilesDropped;
            refused = false;
            canvases.Apply(std::span<const Accumulation::CanvasDab>(&dab, 1), ownerOf, &snapshot);

            for(std::size_t index = first; index < snapshot.keys.size(); ++index)
            {
                const std::uint64_t key = snapshot.keys[index];
                m_matterCanvases.known.insert(key);

                // A tile that existed before (someone else's paint) is only remembered; a new one is Matter's.
                if(snapshot.before.erase(key) == 0 && canvases.Find(key))
                {
                    m_matterCanvases.owned.push_back(key);
                }
            }

            while(m_matterCanvases.owned.size() > MatterReference::CanvasTilesOwned)
            {
                EvictMatterCanvasTile(runtime, splats);
            }

            if(refused || canvases.GetStatistics().tilesDropped != dropped)
            {
                Accumulation::Splat splat = dab.splat;
                splat.radius = (std::max)(splat.radius, Accumulation::VoxelSize);
                splats.push_back(splat);
                ++m_matterCanvases.canvasToVolume;
            }
        }
    }

    if(!splats.empty())
    {
        runtime.SplatAccumulation(splats);
    }
}
