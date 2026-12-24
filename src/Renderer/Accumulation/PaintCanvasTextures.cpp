#include "Renderer/Accumulation/PaintCanvasTextures.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <cstring>

namespace
{
    constexpr D3D12_RESOURCE_STATES ShaderReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    std::size_t RowPitch(std::int32_t width)
    {
        const std::size_t bytes = static_cast<std::size_t>(width) * sizeof(std::uint32_t);
        return (bytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~static_cast<std::size_t>(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    }
}

void PaintCanvasTextures::Initialize(ID3D12Device* device, DescriptorHeap& resourceHeap)
{
    m_device = device;
    m_resourceHeap = &resourceHeap;
}

void PaintCanvasTextures::Shutdown()
{
    for(auto& [key, tile] : m_tiles)
    {
        if(tile.texture)
        {
            tile.texture->Shutdown();
        }
    }

    for(auto& [fence, texture] : m_retiring)
    {
        texture->Shutdown();
    }

    m_tiles.clear();
    m_retiring.clear();
    m_pending.clear();
    m_pendingRemovals.clear();
    m_pendingReset = false;
}

void PaintCanvasTextures::QueueRegions(Pending& pending, const Accumulation::CanvasTile& tile, std::int32_t x0, std::int32_t y0,
    std::int32_t x1, std::int32_t y1) const
{
    // The rectangle at every level: a coarser texel changes when any level-0 texel under it did.
    for(std::uint32_t level = 0; level < Accumulation::CanvasMipCount; ++level)
    {
        const std::int32_t round = (1 << level) - 1;
        Region region;
        region.level = level;
        region.x = x0 >> level;
        region.y = y0 >> level;
        region.width = ((x1 + round) >> level) - region.x;
        region.height = ((y1 + round) >> level) - region.y;

        if(region.width <= 0 || region.height <= 0)
        {
            continue;
        }

        Accumulation::CanvasStore::MipTexels(tile, level, region.x, region.y, region.x + region.width, region.y + region.height,
            region.texels);
        pending.regions.push_back(std::move(region));
    }
}

void PaintCanvasTextures::Apply(const Accumulation::CanvasFrame& frame, const Accumulation::CanvasStore& store)
{
    if(frame.reset)
    {
        m_pendingReset = true;
        m_pending.clear();
        m_pendingRemovals.clear();
    }

    for(const std::uint64_t key : frame.removed)
    {
        std::erase_if(m_pending, [key](const Pending& pending) { return pending.key == key; });
        m_pendingRemovals.push_back(key);
    }

    for(const std::uint64_t key : frame.added)
    {
        const Accumulation::CanvasTile* tile = store.Find(key);
        Pending pending;
        pending.key = key;
        pending.create = true;

        if(!tile || !BuildCanvasDecalInstance(store, key, 0u, pending.instance))
        {
            continue;
        }

        std::erase_if(m_pending, [key](const Pending& waiting) { return waiting.key == key; });
        QueueRegions(pending, *tile, 0, 0, Accumulation::CanvasTexels, Accumulation::CanvasTexels);
        m_pending.push_back(std::move(pending));
    }

    for(const Accumulation::CanvasFrame::Rectangle& rectangle : frame.dirty)
    {
        const Accumulation::CanvasTile* tile = store.Find(rectangle.key);
        // A tile known here (resident, or its creation waiting, and not leaving); others are not ours to change.
        const bool removing = std::find(m_pendingRemovals.begin(), m_pendingRemovals.end(), rectangle.key) !=
            m_pendingRemovals.end();
        const bool waiting = std::any_of(m_pending.begin(), m_pending.end(),
            [&rectangle](const Pending& pending) { return pending.key == rectangle.key && pending.create; });

        if(!tile || (!waiting && (removing || !m_tiles.contains(rectangle.key))))
        {
            continue;
        }

        Pending pending;
        pending.key = rectangle.key;
        QueueRegions(pending, *tile, rectangle.x0, rectangle.y0, rectangle.x1, rectangle.y1);
        m_pending.push_back(std::move(pending));
    }
}

void PaintCanvasTextures::RemoveTile(std::uint64_t key, DecalScene& scene, std::uint64_t lastSubmissionFence)
{
    const auto found = m_tiles.find(key);

    if(found == m_tiles.end())
    {
        return;
    }

    if(found->second.listed)
    {
        scene.Patch({}, std::array{found->second.instance.key});
    }

    // Only frames already submitted can read it: this frame's records no longer list it.
    if(found->second.texture)
    {
        m_retiring.emplace_back(lastSubmissionFence, std::move(found->second.texture));
    }

    m_tiles.erase(found);
}

void PaintCanvasTextures::Record(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, DecalScene& scene,
    std::uint64_t lastSubmissionFence, std::uint64_t completedFence)
{
    while(!m_retiring.empty() && m_retiring.front().first <= completedFence)
    {
        m_retiring.front().second->Shutdown();
        m_retiring.pop_front();
    }

    if(!commandList || !m_device || !m_resourceHeap)
    {
        return;
    }

    // Stage 1: removals (a reset removes every tile).
    if(m_pendingReset)
    {
        m_pendingReset = false;
        std::vector<std::uint64_t> keys;

        for(const auto& [key, tile] : m_tiles)
        {
            keys.push_back(key);
        }

        for(const std::uint64_t key : keys)
        {
            RemoveTile(key, scene, lastSubmissionFence);
        }
    }

    for(const std::uint64_t key : m_pendingRemovals)
    {
        RemoveTile(key, scene, lastSubmissionFence);
    }

    m_pendingRemovals.clear();

    // Stage 2: copies, in order, within the frame's budget (at least one region a frame).
    std::size_t bytes = 0;
    std::vector<std::byte> staging;
    std::unordered_set<std::uint64_t> copiedTiles;

    while(!m_pending.empty())
    {
        Pending& pending = m_pending.front();

        if(pending.create && pending.nextRegion == 0 && !m_tiles.contains(pending.key))
        {
            const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
            auto texture = std::make_unique<Texture>();

            if(!texture->Initialize(m_device, Accumulation::CanvasTexels, Accumulation::CanvasTexels, 1,
                Accumulation::CanvasMipCount, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE,
                D3D12_RESOURCE_STATE_COPY_DEST) || !texture->CreateSRV(m_device, *m_resourceHeap))
            {
                Log::Error("Paint canvases: a tile's texture cannot be created; its paint does not draw.");
                texture->Shutdown();
                m_pending.pop_front();
                continue;
            }

            texture->GetResource()->SetName(L"Paint canvas tile");
            Tile tile;
            tile.texture = std::move(texture);
            tile.instance = pending.instance;
            tile.instance.materialRow = tile.texture->GetDescriptorIndex();
            m_tiles.emplace(pending.key, std::move(tile));
        }

        const auto found = m_tiles.find(pending.key);

        if(found == m_tiles.end() || !found->second.texture)
        {
            m_pending.pop_front();
            continue;
        }

        Texture& texture = *found->second.texture;
        bool outOfSpace = false;

        while(pending.nextRegion < pending.regions.size())
        {
            const Region& region = pending.regions[pending.nextRegion];
            const std::size_t pitch = RowPitch(region.width);
            const std::size_t size = pitch * static_cast<std::size_t>(region.height);

            if(bytes != 0 && bytes + size > UploadBytesPerFrame)
            {
                outOfSpace = true;
                break;
            }

            staging.assign(size, std::byte{0});

            for(std::int32_t row = 0; row < region.height; ++row)
            {
                std::memcpy(staging.data() + pitch * static_cast<std::size_t>(row),
                    region.texels.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(region.width),
                    static_cast<std::size_t>(region.width) * sizeof(std::uint32_t));
            }

            UploadLocation location;

            if(uploadBuffer.Allocate(staging.data(), size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, location) == 0)
            {
                outOfSpace = true;
                break;
            }

            if(copiedTiles.insert(pending.key).second)
            {
                texture.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
            }

            D3D12_TEXTURE_COPY_LOCATION source = {};
            source.pResource = location.resource;
            source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            source.PlacedFootprint.Offset = location.offset;
            source.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            source.PlacedFootprint.Footprint.Width = static_cast<UINT>(region.width);
            source.PlacedFootprint.Footprint.Height = static_cast<UINT>(region.height);
            source.PlacedFootprint.Footprint.Depth = 1;
            source.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(pitch);
            D3D12_TEXTURE_COPY_LOCATION destination = {};
            destination.pResource = texture.GetResource();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            destination.SubresourceIndex = region.level;
            commandList->CopyTextureRegion(&destination, static_cast<UINT>(region.x), static_cast<UINT>(region.y), 0, &source,
                nullptr);
            bytes += size;
            ++pending.nextRegion;
        }

        if(outOfSpace)
        {
            break;
        }

        m_pending.pop_front();
    }

    // Every copied texture readable by every stage (the resolve, the ray-traced tiers and forward glass).
    for(const std::uint64_t key : copiedTiles)
    {
        const auto found = m_tiles.find(key);

        if(found != m_tiles.end() && found->second.texture)
        {
            found->second.texture->Transition(commandList, ShaderReadState);
        }
    }

    // Stage 3: tiles whose first copy is complete join the decal table (a tile still waiting for its first copy, or for a canvas
    // slot that is still retiring, tries again next frame).
    std::unordered_set<std::uint64_t> waiting;

    for(const Pending& pending : m_pending)
    {
        if(pending.create)
        {
            waiting.insert(pending.key);
        }
    }

    std::vector<DecalInstance> joining;

    for(const auto& [key, tile] : m_tiles)
    {
        if(!tile.listed && !waiting.contains(key))
        {
            joining.push_back(tile.instance);
        }
    }

    if(joining.empty())
    {
        return;
    }

    scene.Patch(joining, {});

    for(auto& [key, tile] : m_tiles)
    {
        tile.listed = tile.listed || (!waiting.contains(key) && scene.SlotOf(tile.instance.key) != UINT32_MAX);
    }
}
