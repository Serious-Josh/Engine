#include "LocalShadowAtlas.h"
#include "Renderer/ColorSpace.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/ShaderData.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>

namespace
{
    constexpr std::uint32_t SceneLightPoint = 0u;
    constexpr std::uint32_t SceneLightSpot = 1u;
    // Area lights (A4, AL7): ray hits light Area Lights as a point at the centre with a cosine lobe, so they join the world
    // cells (never the atlas); their reach adds the panel's bounding radius, their order their on-axis intensity L * A.
    constexpr std::uint32_t SceneLightArea = 6u;

    float CellLightReach(const GPULight& light)
    {
        return std::abs(light.range) + (light.type == SceneLightArea ? (std::max)(light.padding[1], 0.0f) : 0.0f);
    }
    // Spots wider than this (cos of the half angle, 60°) take six faces as a point does.
    constexpr float SingleFaceSpotCosine = 0.5f;

    std::uint64_t HashLight(const GPULight& light)
    {
        // FNV-1a over the fields that shape the shadow: position, type, direction, range and cone.
        std::uint64_t hash = 1469598103934665603ull;
        const auto mix = [&](const void* data, std::size_t bytes)
        {
            const auto* bytesIn = static_cast<const std::uint8_t*>(data);

            for(std::size_t index = 0; index < bytes; ++index)
            {
                hash = (hash ^ bytesIn[index]) * 1099511628211ull;
            }
        };

        mix(light.position, sizeof(light.position));
        mix(&light.type, sizeof(light.type));
        mix(light.direction, sizeof(light.direction));
        mix(&light.range, sizeof(light.range));
        mix(&light.cosOuterCone, sizeof(light.cosOuterCone));
        return hash;
    }

    float Luminance(const float (&radiance)[3])
    {
        const auto& weights = ColorSpace::WorkingLuminanceWeights();
        return float(weights[0]) * radiance[0] + float(weights[1]) * radiance[1] + float(weights[2]) * radiance[2];
    }

    // The camera frustum's six planes (inward normals, column-vector viewProjection, depth 0..1).
    std::array<float[4], 6> FrustumPlanes(const Matrix4& viewProjection)
    {
        std::array<float[4], 6> planes{};
        const auto row = [&](int index, int column) { return viewProjection.m[index][column]; };

        for(int column = 0; column < 4; ++column)
        {
            planes[0][column] = row(3, column) + row(0, column);
            planes[1][column] = row(3, column) - row(0, column);
            planes[2][column] = row(3, column) + row(1, column);
            planes[3][column] = row(3, column) - row(1, column);
            planes[4][column] = row(2, column);
            planes[5][column] = row(3, column) - row(2, column);
        }

        for(auto& plane : planes)
        {
            const float length = std::sqrt(plane[0] * plane[0] + plane[1] * plane[1] + plane[2] * plane[2]);

            if(length > 0.0f)
            {
                for(float& value : plane)
                {
                    value /= length;
                }
            }
        }

        return planes;
    }

    bool SphereInFrustum(const std::array<float[4], 6>& planes, const float (&centre)[3], float radius)
    {
        for(const auto& plane : planes)
        {
            if(plane[0] * centre[0] + plane[1] * centre[1] + plane[2] * centre[2] + plane[3] < -radius)
            {
                return false;
            }
        }

        return true;
    }

    bool SphereTouchesBounds(const Vector3& centre, float radius, const LocalShadowAtlas::Bounds& bounds)
    {
        const float point[3] = {centre.x, centre.y, centre.z};
        float distanceSquared = 0.0f;

        for(int axis = 0; axis < 3; ++axis)
        {
            const float nearest = std::clamp(point[axis], bounds.min[axis], bounds.max[axis]);
            distanceSquared += (point[axis] - nearest) * (point[axis] - nearest);
        }

        return distanceSquared <= radius * radius;
    }
}

bool LocalShadowAtlas::EnsureData(ID3D12Device* device, DescriptorHeap& resourceHeap)
{
    if(HasData())
    {
        return true;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::LegacyRayTracing);
    const std::uint32_t bytes = DataBytes;

    if(!m_data.InitializeGPUWritable(device, bytes) || !m_data.CreateRawSRV(device, resourceHeap))
    {
        Log::Error("Failed to create the Ray Tracing shadow data; ray hits trace their own shadow rays.");
        m_data.Shutdown();
        return false;
    }

    m_dataBytes = bytes;
    m_gridUploaded = false;

    // ENGINE_RT_SHADOW_LIGHTS=<n>: at most n shadowed Lights (A/B; default MaximumLights).
    if(const char* value = std::getenv("ENGINE_RT_SHADOW_LIGHTS"); value && *value)
    {
        m_maximumLights = std::clamp<std::uint32_t>(std::uint32_t(std::strtoul(value, nullptr, 10)), 0u, MaximumLights);
        Log::Info("Ray Tracing shadow atlas: at most " + std::to_string(m_maximumLights) + " shadowed Lights (ENGINE_RT_SHADOW_LIGHTS).");
    }

    return true;
}

LocalShadowAtlas::TileRect LocalShadowAtlas::GetTileRect(std::uint32_t tile) noexcept
{
    for(std::uint32_t band = BandCount; band-- > 0u;)
    {
        if(tile >= BandFirstTile[band])
        {
            const std::uint32_t local = tile - BandFirstTile[band];
            const std::uint32_t size = BandTileSize[band];
            const std::uint32_t perRow = AtlasWidth / size;
            return {(local % perRow) * size, BandTop[band] + (local / perRow) * size, size};
        }
    }

    return {};
}

bool LocalShadowAtlas::EnsureAtlas(ID3D12Device* device, DescriptorHeap& dsvHeap, DescriptorHeap& resourceHeap)
{
    if(m_atlasCreated)
    {
        return true;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::LegacyRayTracing);

    if(!m_atlas.Initialize(device, AtlasWidth, AtlasHeight, dsvHeap, resourceHeap, 1.0f))
    {
        Log::Error("Failed to create the local light shadow atlas; point and spot Lights stay unshadowed.");
        m_atlas.Shutdown();
        return false;
    }

    m_atlasCreated = true;
    m_entries.clear();
    return true;
}

void LocalShadowAtlas::Release()
{
    m_atlas.Shutdown();
    m_data.Shutdown();
    m_dataBytes = 0;
    m_atlasCreated = false;
    m_entries.clear();
    m_publishedLights = 0;
    m_gridLightHash = 0;
    m_gridOrigin[0] = m_gridOrigin[1] = m_gridOrigin[2] = INT32_MIN;
    m_gridUploaded = false;
}

bool LocalShadowAtlas::BuildEntry(const GPULight& light, std::uint32_t band, Entry& entry)
{
    const float range = std::abs(light.range);
    const Vector3 position{light.position[0], light.position[1], light.position[2]};
    const float nearPlane = (std::max)(0.02f, range * 0.002f);
    const std::uint32_t tileSize = BandTileSize[band];
    const float border = float(tileSize) / float(tileSize - 2u * BorderTexels);
    entry.position = position;
    entry.range = range;
    entry.band = band;

    Vector3 axis{light.direction[0], light.direction[1], light.direction[2]};
    const float axisLength = axis.Length();
    const bool singleFace = light.type == SceneLightSpot && axisLength > 0.0f &&
        light.cosOuterCone >= SingleFaceSpotCosine && light.cosOuterCone < 1.0f;

    if(singleFace)
    {
        axis = axis * (1.0f / axisLength);
        const float cosine = std::clamp(light.cosOuterCone, SingleFaceSpotCosine, 0.9999f);
        const float tanHalf = std::sqrt(1.0f - cosine * cosine) / cosine * border;
        const Vector3 up = std::abs(axis.y) > 0.99f ? Vector3{1.0f, 0.0f, 0.0f} : Vector3{0.0f, 1.0f, 0.0f};
        entry.faces = 1;
        entry.viewProjection[0] = Matrix4::Perspective(2.0f * std::atan(tanHalf), 1.0f, nearPlane, range) *
            Matrix4::LookAt(position, position + axis, up);
        entry.texelPerMetre = 2.0f * tanHalf / float(tileSize);
        return true;
    }

    // Cube faces in DeferredLighting.hlsl's order (+X, -X, +Y, -Y, +Z, -Z), each widened by the border.
    static const Vector3 forwards[6] = {{1.0f, 0.0f, 0.0f}, {-1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, -1.0f, 0.0f},
        {0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.0f}};
    static const Vector3 ups[6] = {{0.0f, 1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, -1.0f}, {0.0f, 0.0f, 1.0f},
        {0.0f, 1.0f, 0.0f}, {0.0f, 1.0f, 0.0f}};
    const Matrix4 projection = Matrix4::Perspective(2.0f * std::atan(border), 1.0f, nearPlane, range);
    entry.faces = 6;

    for(std::uint32_t face = 0; face < 6; ++face)
    {
        entry.viewProjection[face] = projection * Matrix4::LookAt(position, position + forwards[face], ups[face]);
    }

    entry.texelPerMetre = 2.0f * border / float(tileSize);
    return true;
}

void LocalShadowAtlas::Plan(const SceneLightTable& table, const Matrix4& cameraViewProjection, const Vector3& cameraPosition,
    const std::vector<Bounds>& changed, bool invalidateAll, std::vector<FaceDraw>& draws)
{
    draws.clear();
    ++m_frame;

    for(Entry& entry : m_entries)
    {
        entry.lightIndex = UINT32_MAX;
        const std::uint32_t all = (1u << entry.faces) - 1u;

        if(invalidateAll)
        {
            entry.drawnMask = 0;
            entry.pendingMask = all;
            continue;
        }

        for(const Bounds& bounds : changed)
        {
            if(SphereTouchesBounds(entry.position, entry.range, bounds))
            {
                entry.pendingMask = all;
                break;
            }
        }
    }

    // Candidates: point and spot Lights whose range reaches the view, strongest at the camera first.
    struct Candidate
    {
        std::uint32_t index;
        float score;
    };

    std::vector<Candidate> candidates;
    const auto planes = FrustumPlanes(cameraViewProjection);
    const std::uint32_t lightCount = (std::min)(table.lightCount, LightMapCapacity);

    for(std::uint32_t index = 0; index < lightCount; ++index)
    {
        const GPULight& light = table.lights[index];
        const float range = std::abs(light.range);
        const float luminance = Luminance(light.radiance);

        if((light.type != SceneLightPoint && light.type != SceneLightSpot) || !(range > 0.0f) || !(luminance > 0.0f) ||
            !std::isfinite(range) || !SphereInFrustum(planes, light.position, range))
        {
            continue;
        }

        const float dx = light.position[0] - cameraPosition.x;
        const float dy = light.position[1] - cameraPosition.y;
        const float dz = light.position[2] - cameraPosition.z;
        candidates.push_back({index, luminance / (std::max)(dx * dx + dy * dy + dz * dz, 1.0f)});
    }

    std::stable_sort(candidates.begin(), candidates.end(),
        [](const Candidate& a, const Candidate& b) { return a.score > b.score; });

    // Choose within the light and band budgets, strongest first. A cached entry is kept (its band and drawn faces) while its
    // band has room, unless the Light would now get a band two sizes larger; a new Light takes the largest band with room.
    std::uint32_t bandUsed[BandCount] = {};
    std::uint32_t chosen = 0;
    std::vector<Entry> fresh;
    std::unordered_map<std::uint64_t, std::size_t> cachedByKey;
    cachedByKey.reserve(m_entries.size());

    for(std::size_t index = 0; index < m_entries.size(); ++index)
    {
        cachedByKey.emplace(m_entries[index].key, index);
    }

    const auto facesOf = [](const GPULight& light)
    {
        const float axisLength = std::sqrt(light.direction[0] * light.direction[0] + light.direction[1] * light.direction[1] +
            light.direction[2] * light.direction[2]);
        return light.type == SceneLightSpot && axisLength > 0.0f && light.cosOuterCone >= SingleFaceSpotCosine &&
            light.cosOuterCone < 1.0f ? 1u : 6u;
    };

    for(const Candidate& candidate : candidates)
    {
        if(chosen == m_maximumLights)
        {
            break;
        }

        const GPULight& light = table.lights[candidate.index];
        const std::uint32_t faces = facesOf(light);
        std::uint32_t desired = BandCount;

        for(std::uint32_t band = 0; band < BandCount; ++band)
        {
            if(bandUsed[band] + faces <= BandTiles[band])
            {
                desired = band;
                break;
            }
        }

        if(desired == BandCount)
        {
            continue;
        }

        const std::uint64_t key = HashLight(light);
        const auto cached = cachedByKey.find(key);

        if(cached != cachedByKey.end())
        {
            Entry& entry = m_entries[cached->second];
            const bool keep = entry.lightIndex == UINT32_MAX && entry.faces == faces &&
                bandUsed[entry.band] + faces <= BandTiles[entry.band] && entry.band < desired + 2u;

            if(keep)
            {
                entry.lightIndex = candidate.index;
                entry.score = candidate.score;
                entry.lastFrame = m_frame;
                bandUsed[entry.band] += faces;
                ++chosen;
                continue;
            }

            if(entry.lightIndex == UINT32_MAX)
            {
                // Moving up a band: the old tiles go back to their band.
                entry.key = 0;
                entry.lastFrame = 0;
            }
        }

        Entry entry{};

        if(!BuildEntry(light, desired, entry))
        {
            continue;
        }

        entry.key = key;
        entry.lightIndex = candidate.index;
        entry.score = candidate.score;
        entry.lastFrame = m_frame;
        entry.pendingMask = (1u << entry.faces) - 1u;
        bandUsed[desired] += entry.faces;
        ++chosen;
        fresh.push_back(entry);
    }

    // Tiles for the new Lights, per band: free ones first, then those of cached Lights not chosen this frame (oldest first).
    std::array<bool, TileCount> owned{};

    for(const Entry& entry : m_entries)
    {
        for(std::uint32_t face = 0; face < entry.faces; ++face)
        {
            owned[entry.tiles[face]] = true;
        }
    }

    for(std::uint32_t band = 0; band < BandCount; ++band)
    {
        const std::uint32_t first = BandFirstTile[band];
        const std::uint32_t last = first + BandTiles[band];
        std::uint32_t needed = 0;

        for(const Entry& entry : fresh)
        {
            needed += entry.band == band ? entry.faces : 0u;
        }

        if(needed == 0)
        {
            continue;
        }

        const auto freeTiles = [&]
        {
            return std::uint32_t(std::count(owned.begin() + first, owned.begin() + last, false));
        };

        while(freeTiles() < needed)
        {
            auto oldest = m_entries.end();

            for(auto entry = m_entries.begin(); entry != m_entries.end(); ++entry)
            {
                if(entry->band == band && entry->lightIndex == UINT32_MAX &&
                    (oldest == m_entries.end() || entry->lastFrame < oldest->lastFrame))
                {
                    oldest = entry;
                }
            }

            if(oldest == m_entries.end())
            {
                break;
            }

            for(std::uint32_t face = 0; face < oldest->faces; ++face)
            {
                owned[oldest->tiles[face]] = false;
            }

            m_entries.erase(oldest);
        }

        std::uint32_t nextTile = first;

        for(Entry& entry : fresh)
        {
            if(entry.band != band)
            {
                continue;
            }

            bool placed = true;

            for(std::uint32_t face = 0; face < entry.faces; ++face)
            {
                while(nextTile < last && owned[nextTile])
                {
                    ++nextTile;
                }

                if(nextTile == last)
                {
                    placed = false;
                    break;
                }

                entry.tiles[face] = nextTile;
                owned[nextTile] = true;
            }

            if(placed)
            {
                m_entries.push_back(entry);
            }
        }
    }

    // The faces to draw now: Lights not yet shown first, then dirty ones, each strongest first, within the budget.
    std::vector<Entry*> order;

    for(Entry& entry : m_entries)
    {
        if(entry.lightIndex != UINT32_MAX && entry.pendingMask != 0)
        {
            order.push_back(&entry);
        }
    }

    std::stable_sort(order.begin(), order.end(),
        [](const Entry* a, const Entry* b)
        {
            const std::uint32_t allA = (1u << a->faces) - 1u;
            const std::uint32_t allB = (1u << b->faces) - 1u;
            const bool shownA = a->drawnMask == allA;
            const bool shownB = b->drawnMask == allB;
            return shownA != shownB ? !shownA : a->score > b->score;
        });

    std::uint32_t budget = FaceBudget;
    // A face's cost in 128² units, by band (512²: 4, 256²: 2, 128²: 1).
    static constexpr std::uint32_t BandFaceCost[BandCount] = {4u, 2u, 1u};

    for(Entry* entry : order)
    {
        const std::uint32_t cost = BandFaceCost[entry->band];

        for(std::uint32_t face = 0; face < entry->faces && budget >= cost; ++face)
        {
            if((entry->pendingMask & (1u << face)) != 0u)
            {
                budget -= cost;
                draws.push_back({entry->tiles[face], entry->viewProjection[face]});
                entry->pendingMask &= ~(1u << face);
                entry->drawnMask |= 1u << face;
            }
        }
    }
}

void LocalShadowAtlas::BuildGrid(const SceneLightTable& table, const int (&origin)[3])
{
    m_gridCounts.assign(GridCellCount, 0u);
    m_gridLists.assign(std::size_t(GridCellCount) * CellLightCapacity, 0u);
    const int dims[3] = {int(GridCellsX), int(GridCellsY), int(GridCellsZ)};
    const std::uint32_t lightCount = (std::min)(table.lightCount, LightMapCapacity);

    // Brightest first, so a full cell keeps the brightest Lights reaching it.
    std::vector<std::pair<float, std::uint32_t>> order;
    order.reserve(lightCount);

    for(std::uint32_t index = 0; index < lightCount; ++index)
    {
        const GPULight& light = table.lights[index];
        const float range = CellLightReach(light);
        const float luminance = Luminance(light.radiance) * (light.type == SceneLightArea ? light.cosInnerCone : 1.0f);

        if((light.type == SceneLightPoint || light.type == SceneLightSpot || light.type == SceneLightArea) && range > 0.0f &&
            std::isfinite(range) && luminance > 0.0f)
        {
            order.emplace_back(luminance, index);
        }
    }

    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

    for(const auto& [luminance, lightIndex] : order)
    {
        const GPULight& light = table.lights[lightIndex];
        const float range = CellLightReach(light);
        int low[3];
        int high[3];
        bool outside = false;

        for(int axis = 0; axis < 3; ++axis)
        {
            low[axis] = (std::max)(int(std::floor((light.position[axis] - range) / CellSize)) - origin[axis], 0);
            high[axis] = (std::min)(int(std::floor((light.position[axis] + range) / CellSize)) - origin[axis], dims[axis] - 1);
            outside = outside || low[axis] > high[axis];
        }

        if(outside)
        {
            continue;
        }

        const float rangeSquared = range * range;

        for(int z = low[2]; z <= high[2]; ++z)
        {
            const float zMinimum = float(origin[2] + z) * CellSize;
            const float zNearest = std::clamp(light.position[2], zMinimum, zMinimum + CellSize);
            const float zDistance = (light.position[2] - zNearest) * (light.position[2] - zNearest);

            for(int y = low[1]; y <= high[1]; ++y)
            {
                const float yMinimum = float(origin[1] + y) * CellSize;
                const float yNearest = std::clamp(light.position[1], yMinimum, yMinimum + CellSize);
                const float yzDistance = zDistance + (light.position[1] - yNearest) * (light.position[1] - yNearest);

                if(yzDistance > rangeSquared)
                {
                    continue;
                }

                for(int x = low[0]; x <= high[0]; ++x)
                {
                    // The cell's box against the Light's sphere.
                    const float xMinimum = float(origin[0] + x) * CellSize;
                    const float xNearest = std::clamp(light.position[0], xMinimum, xMinimum + CellSize);
                    const std::uint32_t index = (std::uint32_t(z) * GridCellsY + std::uint32_t(y)) * GridCellsX + std::uint32_t(x);

                    if(yzDistance + (light.position[0] - xNearest) * (light.position[0] - xNearest) > rangeSquared ||
                        m_gridCounts[index] == CellLightCapacity)
                    {
                        continue;
                    }

                    m_gridLists[std::size_t(index) * CellLightCapacity + m_gridCounts[index]] = std::uint16_t(lightIndex);
                    ++m_gridCounts[index];
                }
            }
        }
    }
}

bool LocalShadowAtlas::Publish(ID3D12GraphicsCommandList* commandList, UploadBuffer& upload, const SceneLightTable& table,
    const Vector3& cameraPosition, const SunCascades& sun)
{
    m_publishedLights = 0;

    if(!HasData())
    {
        return false;
    }

    const std::uint32_t lightCount = (std::min)(table.lightCount, LightMapCapacity);
    const std::uint32_t bytes = LightMapOffset + lightCount * 4u;
    m_staging.assign(bytes, 0u);
    std::memset(m_staging.data() + LightMapOffset, 0xFF, lightCount * 4u);
    std::uint32_t shadowed = 0;
    const std::uint32_t cascadeCount = (std::min)(sun.cascadeCount, 4u);

    for(std::uint32_t cascade = 0; cascade < cascadeCount; ++cascade)
    {
        std::memcpy(m_staging.data() + cascade * 64u, &sun.viewProjection[cascade], sizeof(Matrix4));
    }

    std::memcpy(m_staging.data() + 256u, sun.mapIndex, 16u);
    std::memcpy(m_staging.data() + 272u, sun.texelWorldSize, 16u);
    std::memcpy(m_staging.data() + 288u, sun.depthRange, 16u);

    // Records strongest first.
    std::vector<const Entry*> ordered;

    for(const Entry& entry : m_entries)
    {
        const std::uint32_t all = (1u << entry.faces) - 1u;

        if(m_atlasCreated && entry.lightIndex != UINT32_MAX && entry.drawnMask == all && entry.lightIndex < lightCount)
        {
            ordered.push_back(&entry);
        }
    }

    std::stable_sort(ordered.begin(), ordered.end(), [](const Entry* a, const Entry* b) { return a->score > b->score; });

    for(const Entry* entry : ordered)
    {
        if(shadowed == MaximumLights)
        {
            break;
        }

        for(std::uint32_t face = 0; face < entry->faces; ++face)
        {
            const std::uint32_t tile = entry->tiles[face];
            const TileRect rect = GetTileRect(tile);
            std::uint8_t* record = m_staging.data() + TileRecordOffset + tile * TileRecordBytes;
            std::memcpy(record, &entry->viewProjection[face], sizeof(Matrix4));
            // {atlas u, atlas v of the tile's corner, tile size in texels, world texel per metre}.
            const float extra[4] = {float(rect.x) / float(AtlasWidth), float(rect.y) / float(AtlasHeight), float(rect.size),
                entry->texelPerMetre};
            std::memcpy(record + 64, extra, sizeof(extra));
        }

        std::uint32_t lightRecord[8] = {};

        for(std::uint32_t face = 0; face < entry->faces; ++face)
        {
            lightRecord[face] = entry->tiles[face];
        }

        lightRecord[6] = entry->faces;
        lightRecord[7] = entry->lightIndex;
        std::memcpy(m_staging.data() + LightRecordOffset + shadowed * LightRecordBytes, lightRecord, sizeof(lightRecord));
        std::memcpy(m_staging.data() + LightMapOffset + entry->lightIndex * 4u, &shadowed, sizeof(shadowed));
        ++shadowed;
    }

    const std::uint32_t header[4] = {cascadeCount, sun.resolution, shadowed,
        m_atlasCreated ? m_atlas.GetSRVIndex() : 0xFFFFFFFFu};
    std::memcpy(m_staging.data() + 304u, header, sizeof(header));
    UploadLocation source;

    if(upload.Allocate(m_staging.data(), bytes, 16, source) == 0)
    {
        return false;
    }

    // The world grid: recentred on the camera when it comes within GridRecentreMargin cells of an edge, rebuilt then and
    // when the Lights change (a hash of the table).
    const float camera[3] = {cameraPosition.x, cameraPosition.y, cameraPosition.z};
    const int dims[3] = {int(GridCellsX), int(GridCellsY), int(GridCellsZ)};
    int origin[3] = {m_gridOrigin[0], m_gridOrigin[1], m_gridOrigin[2]};
    bool recentre = !m_gridUploaded;

    for(int axis = 0; axis < 3; ++axis)
    {
        const int cell = int(std::floor(camera[axis] / CellSize));
        recentre = recentre || cell - origin[axis] < GridRecentreMargin || origin[axis] + dims[axis] - 1 - cell < GridRecentreMargin;
    }

    if(recentre)
    {
        for(int axis = 0; axis < 3; ++axis)
        {
            origin[axis] = int(std::floor(camera[axis] / CellSize)) - dims[axis] / 2;
        }
    }

    std::uint64_t lightHash = 1469598103934665603ull;
    const auto* lightBytes = reinterpret_cast<const std::uint8_t*>(table.lights.data());

    for(std::size_t byte = 0; byte < std::size_t(lightCount) * sizeof(GPULight); ++byte)
    {
        lightHash = (lightHash ^ lightBytes[byte]) * 1099511628211ull;
    }

    const bool gridChanged = recentre || lightHash != m_gridLightHash || origin[0] != m_gridOrigin[0] ||
        origin[1] != m_gridOrigin[1] || origin[2] != m_gridOrigin[2];
    UploadLocation gridSource;

    if(gridChanged)
    {
        BuildGrid(table, origin);
        const std::uint32_t gridBytes = DataBytes - GridHeaderOffset;
        std::vector<std::uint8_t> grid(gridBytes, 0u);
        const float originMetres[4] = {float(origin[0]) * CellSize, float(origin[1]) * CellSize, float(origin[2]) * CellSize,
            CellSize};
        const std::uint32_t gridHeader[4] = {GridCellsX, GridCellsY, GridCellsZ, CellLightCapacity};
        std::memcpy(grid.data(), originMetres, sizeof(originMetres));
        std::memcpy(grid.data() + 16u, gridHeader, sizeof(gridHeader));
        std::memcpy(grid.data() + (GridCountOffset - GridHeaderOffset), m_gridCounts.data(), m_gridCounts.size());
        std::memcpy(grid.data() + (GridListOffset - GridHeaderOffset), m_gridLists.data(),
            m_gridLists.size() * sizeof(std::uint16_t));

        if(upload.Allocate(grid.data(), gridBytes, 16, gridSource) == 0)
        {
            return false;
        }
    }

    m_data.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    commandList->CopyBufferRegion(m_data.GetResource(), 0, source.resource, source.offset, bytes);

    if(gridChanged)
    {
        commandList->CopyBufferRegion(m_data.GetResource(), GridHeaderOffset, gridSource.resource, gridSource.offset,
            DataBytes - GridHeaderOffset);
        m_gridLightHash = lightHash;
        std::memcpy(m_gridOrigin, origin, sizeof(origin));
        m_gridUploaded = true;
    }

    m_data.Transition(commandList, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    m_publishedLights = shadowed;
    return true;
}
