#include "Scene/Accumulation/AccumulationBricks.h"

#include "Renderer/Decals/DecalCellHash.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace Accumulation
{
namespace
{
    // Splat centres stay well inside int32 in 1/16 voxels (about +-500 km).
    constexpr double MaximumQuantizedCoordinate = static_cast<double>(1 << 30);
    constexpr std::uint32_t MaximumQuantizedRadius = static_cast<std::uint32_t>(MaximumSplatRadius / VoxelSize) * SubVoxelSteps;
    constexpr std::uint32_t EncodingMagic = 0x31434341u;  // "ACC1"
    constexpr std::uint32_t EncodingVersion = 1u;
    // Paint canvases (2026-12-23): the bricks followed by a canvas section.
    constexpr std::uint32_t EncodingVersionWithCanvases = 2u;
    constexpr std::uint32_t EncodedSnowFlag = 1u;

    std::uint32_t VoxelIndex(std::int32_t x, std::int32_t y, std::int32_t z)
    {
        return static_cast<std::uint32_t>(x + BrickVoxels * (y + BrickVoxels * z));
    }

    void AppendWord(std::vector<std::byte>& bytes, std::uint32_t value)
    {
        for(int shift = 0; shift < 32; shift += 8)
        {
            bytes.push_back(static_cast<std::byte>((value >> shift) & 0xFFu));
        }
    }

    // Runs of equal words: (length, value) pairs covering the page.
    void AppendPage(std::vector<std::byte>& bytes, const Page& page)
    {
        std::size_t index = 0;

        while(index < page.size())
        {
            std::size_t end = index + 1;

            while(end < page.size() && page[end] == page[index])
            {
                ++end;
            }

            AppendWord(bytes, static_cast<std::uint32_t>(end - index));
            AppendWord(bytes, page[index]);
            index = end;
        }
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

        bool PageWords(Page& page)
        {
            std::size_t index = 0;

            while(index < page.size())
            {
                std::uint32_t length = 0;
                std::uint32_t value = 0;

                if(!Word(length) || !Word(value) || length == 0 || length > page.size() - index)
                {
                    return false;
                }

                std::fill_n(page.begin() + static_cast<std::ptrdiff_t>(index), length, value);
                index += length;
            }

            return true;
        }
    };
}

bool Quantize(const Splat& splat, QuantizedSplat& quantized)
{
    quantized = {};
    const double scale = SubVoxelSteps / static_cast<double>(VoxelSize);

    if(!(splat.radius > 0.0f) || !std::isfinite(splat.radius))
    {
        return false;
    }

    for(int axis = 0; axis < 3; ++axis)
    {
        const double value = std::round(static_cast<double>(splat.position[axis]) * scale);

        if(!std::isfinite(value) || std::fabs(value) > MaximumQuantizedCoordinate)
        {
            return false;
        }

        quantized.center[axis] = static_cast<std::int32_t>(value);
    }

    const double radius = std::round(static_cast<double>((std::min)(splat.radius, MaximumSplatRadius)) * scale);
    quantized.radius = std::clamp(static_cast<std::uint32_t>(radius), 1u, MaximumQuantizedRadius);

    for(std::size_t channel = 0; channel < 4; ++channel)
    {
        quantized.dryAmounts |= static_cast<std::uint32_t>(splat.amounts[channel]) << (8 * channel);
    }

    quantized.snowAmounts = static_cast<std::uint32_t>(splat.amounts[4]) | (static_cast<std::uint32_t>(splat.amounts[5]) << 8);
    quantized.hardness = splat.hardness;
    quantized.mode = static_cast<std::uint32_t>(splat.mode);
    return quantized.dryAmounts != 0u || quantized.snowAmounts != 0u;
}

std::uint32_t VoxelWeight(const QuantizedSplat& splat, std::int32_t x, std::int32_t y, std::int32_t z)
{
    // The voxel's centre against the splat's, in 1/16 voxels; every product below fits 32 bits (radius <= 1024).
    const std::int64_t radius = splat.radius;
    const std::array<std::int64_t, 3> delta = {
        static_cast<std::int64_t>(x) * SubVoxelSteps + SubVoxelSteps / 2 - splat.center[0],
        static_cast<std::int64_t>(y) * SubVoxelSteps + SubVoxelSteps / 2 - splat.center[1],
        static_cast<std::int64_t>(z) * SubVoxelSteps + SubVoxelSteps / 2 - splat.center[2]};

    if(std::llabs(delta[0]) >= radius || std::llabs(delta[1]) >= radius || std::llabs(delta[2]) >= radius)
    {
        return 0u;
    }

    const std::uint32_t distanceSquared = static_cast<std::uint32_t>(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
    const std::uint32_t radiusSquared = static_cast<std::uint32_t>(radius * radius);

    if(distanceSquared >= radiusSquared)
    {
        return 0u;
    }

    // Falls off with the squared distance; hardness widens the full-strength core.
    const std::uint32_t fraction = (distanceSquared << 12u) / radiusSquared;
    const std::uint32_t base = WeightOne - fraction;
    return (std::min)(WeightOne, base * 256u / (256u - (splat.hardness & 0xFFu)));
}

std::uint32_t ApplyToVoxel(std::uint32_t voxel, std::uint32_t amounts, std::uint32_t weight, SplatMode mode)
{
    std::uint32_t result = voxel;

    for(std::uint32_t shift = 0; shift < 32u; shift += 8u)
    {
        const std::uint32_t amount = (amounts >> shift) & 0xFFu;

        if(amount == 0u)
        {
            continue;
        }

        const std::uint32_t delta = (amount * weight + WeightOne / 2u) >> 12u;
        const std::uint32_t value = (voxel >> shift) & 0xFFu;
        std::uint32_t updated = value;

        if(mode == SplatMode::Add)
        {
            updated = (std::min)(255u, value + delta);
        }
        else if(mode == SplatMode::Max)
        {
            updated = (std::max)(value, delta);
        }
        else
        {
            updated = value - (std::min)(value, delta);
        }

        result = (result & ~(0xFFu << shift)) | (updated << shift);
    }

    return result;
}

void SplatVoxelBounds(const QuantizedSplat& splat, std::array<std::int32_t, 3>& low, std::array<std::int32_t, 3>& high)
{
    const std::int32_t radius = static_cast<std::int32_t>(splat.radius);

    for(int axis = 0; axis < 3; ++axis)
    {
        // Floor division by 16 (an arithmetic shift).
        low[axis] = (splat.center[axis] - radius) >> 4;
        high[axis] = (splat.center[axis] + radius) >> 4;
    }
}

bool BrickKey(std::int32_t x, std::int32_t y, std::int32_t z, std::uint64_t& key)
{
    return DecalCellHash::PackKey(x, y, z, key);
}

void BrickCoordinate(std::uint64_t key, std::int32_t& x, std::int32_t& y, std::int32_t& z)
{
    DecalCellHash::UnpackKey(key, x, y, z);
}

bool Store::PageEmpty(const Page& page)
{
    return std::all_of(page.begin(), page.end(), [](std::uint32_t voxel) { return voxel == 0u; });
}

const Brick* Store::FindBrick(std::uint64_t key) const
{
    const auto found = m_bricks.find(key);
    return found == m_bricks.end() ? nullptr : &found->second;
}

std::uint32_t Store::VoxelAt(std::int32_t x, std::int32_t y, std::int32_t z, bool snow) const
{
    std::uint64_t key = 0;

    if(!BrickKey(x >> BrickVoxelsLog2, y >> BrickVoxelsLog2, z >> BrickVoxelsLog2, key))
    {
        return 0u;
    }

    const Brick* brick = FindBrick(key);

    if(!brick || (snow && !brick->snow))
    {
        return 0u;
    }

    const std::uint32_t index = VoxelIndex(x & (BrickVoxels - 1), y & (BrickVoxels - 1), z & (BrickVoxels - 1));
    return snow ? (*brick->snow)[index] : brick->dry[index];
}

void Store::Apply(std::span<const Splat> splats, const OwnerOf& ownerOf)
{
    for(const Splat& splat : splats)
    {
        if(m_frameSplats.size() >= SplatsPerFrame)
        {
            ++m_splatsOverflowed;
            continue;
        }

        QuantizedSplat quantized;

        if(!Quantize(splat, quantized))
        {
            continue;
        }

        const std::uint32_t index = static_cast<std::uint32_t>(m_frameSplats.size());
        m_frameSplats.push_back(quantized);
        ApplyOne(quantized, index, ownerOf);
        ++m_splatsApplied;
    }
}

void Store::ApplyOne(const QuantizedSplat& splat, std::uint32_t splatIndex, const OwnerOf& ownerOf)
{
    const SplatMode mode = static_cast<SplatMode>(splat.mode);
    const bool erases = mode == SplatMode::Erase;
    std::array<std::int32_t, 3> low;
    std::array<std::int32_t, 3> high;
    SplatVoxelBounds(splat, low, high);

    for(std::int32_t brickZ = low[2] >> BrickVoxelsLog2; brickZ <= (high[2] >> BrickVoxelsLog2); ++brickZ)
    {
        for(std::int32_t brickY = low[1] >> BrickVoxelsLog2; brickY <= (high[1] >> BrickVoxelsLog2); ++brickY)
        {
            for(std::int32_t brickX = low[0] >> BrickVoxelsLog2; brickX <= (high[0] >> BrickVoxelsLog2); ++brickX)
            {
                std::uint64_t key = 0;

                if(!BrickKey(brickX, brickY, brickZ, key))
                {
                    continue;
                }

                const auto existing = m_bricks.find(key);
                const bool exists = existing != m_bricks.end();

                // An erase never makes a brick; an add needs an owner and room in the pool.
                if(!exists && erases)
                {
                    continue;
                }

                const bool hasSnow = exists && existing->second.snow;
                const bool writesSnow = splat.snowAmounts != 0u && (hasSnow || !erases);
                Page dry = exists ? existing->second.dry : Page{};
                Page snow = hasSnow ? *existing->second.snow : Page{};
                bool changed = false;

                // The splat on this brick's voxels.
                const std::array<std::int32_t, 3> origin = {brickX * BrickVoxels, brickY * BrickVoxels, brickZ * BrickVoxels};

                for(std::int32_t z = (std::max)(low[2], origin[2]); z <= (std::min)(high[2], origin[2] + BrickVoxels - 1); ++z)
                {
                    for(std::int32_t y = (std::max)(low[1], origin[1]); y <= (std::min)(high[1], origin[1] + BrickVoxels - 1); ++y)
                    {
                        for(std::int32_t x = (std::max)(low[0], origin[0]); x <= (std::min)(high[0], origin[0] + BrickVoxels - 1);
                            ++x)
                        {
                            const std::uint32_t weight = VoxelWeight(splat, x, y, z);

                            if(weight == 0u)
                            {
                                continue;
                            }

                            const std::uint32_t index = VoxelIndex(x - origin[0], y - origin[1], z - origin[2]);
                            const std::uint32_t newDry = ApplyToVoxel(dry[index], splat.dryAmounts, weight, mode);
                            changed = changed || newDry != dry[index];
                            dry[index] = newDry;

                            if(writesSnow)
                            {
                                const std::uint32_t newSnow = ApplyToVoxel(snow[index], splat.snowAmounts, weight, mode);
                                changed = changed || newSnow != snow[index];
                                snow[index] = newSnow;
                            }
                        }
                    }
                }

                if(!changed)
                {
                    continue;
                }

                const bool needsSnowPage = writesSnow && !hasSnow && !PageEmpty(snow);
                const std::uint32_t newPages = (exists ? 0u : 1u) + (needsSnowPage ? 1u : 0u);

                if(newPages != 0u && PageCount() + newPages > PageCap)
                {
                    ++m_bricksDropped;
                    continue;
                }

                if(!exists)
                {
                    const std::array<float, 3> centre = {(static_cast<float>(origin[0]) + 0.5f * BrickVoxels) * VoxelSize,
                        (static_cast<float>(origin[1]) + 0.5f * BrickVoxels) * VoxelSize,
                        (static_cast<float>(origin[2]) + 0.5f * BrickVoxels) * VoxelSize};
                    const std::optional<std::uint32_t> owner = ownerOf ? ownerOf(centre) : std::optional<std::uint32_t>(0u);

                    if(!owner)
                    {
                        ++m_bricksDropped;
                        continue;
                    }

                    m_ownerOf[key] = *owner;
                    m_byOwner[*owner].insert(key);
                }

                // The first touch this frame records what the GPU had before it.
                if(!m_touched.contains(key))
                {
                    m_touchedOrder.push_back(key);
                    m_touched[key] = Touched{exists, hasSnow, {}};
                }

                m_touched[key].splats.push_back(splatIndex);
                Brick& brick = m_bricks[key];
                brick.dry = dry;

                if(needsSnowPage)
                {
                    brick.snow = std::make_unique<Page>(snow);
                    ++m_snowPages;
                }
                else if(hasSnow && writesSnow)
                {
                    *brick.snow = snow;
                }
            }
        }
    }
}

void Store::EraseBrick(std::uint64_t key)
{
    const auto found = m_bricks.find(key);

    if(found == m_bricks.end())
    {
        return;
    }

    m_snowPages -= found->second.snow ? 1u : 0u;
    m_bricks.erase(found);
    const auto owner = m_ownerOf.find(key);

    if(owner != m_ownerOf.end())
    {
        const auto set = m_byOwner.find(owner->second);

        if(set != m_byOwner.end())
        {
            set->second.erase(key);

            if(set->second.empty())
            {
                m_byOwner.erase(set);
            }
        }

        m_ownerOf.erase(owner);
    }
}

void Store::InsertOwner(std::uint32_t owner, BrickSet bricks)
{
    for(auto& [key, brick] : bricks)
    {
        EraseBrick(key);
        const std::uint32_t pages = brick.snow ? 2u : 1u;

        if(PageCount() + pages > PageCap)
        {
            ++m_bricksDropped;
            continue;
        }

        m_snowPages += brick.snow ? 1u : 0u;
        m_bricks[key] = std::move(brick);
        m_ownerOf[key] = owner;
        m_byOwner[owner].insert(key);
        m_removed.erase(key);
        m_uploads.insert(key);
    }
}

void Store::RemoveOwner(std::uint32_t owner)
{
    const auto found = m_byOwner.find(owner);

    if(found == m_byOwner.end())
    {
        return;
    }

    const std::vector<std::uint64_t> keys(found->second.begin(), found->second.end());

    for(const std::uint64_t key : keys)
    {
        EraseBrick(key);
        m_uploads.erase(key);
        m_removed.insert(key);
    }
}

void Store::Clear()
{
    m_bricks.clear();
    m_ownerOf.clear();
    m_byOwner.clear();
    m_snowPages = 0;
    m_reset = true;
    m_removed.clear();
    m_snowRemoved.clear();
    m_uploads.clear();
    m_frameSplats.clear();
    m_touchedOrder.clear();
    m_touched.clear();
}

std::array<float, ChannelCount> Store::Read(const std::array<float, 3>& position) const
{
    std::array<float, ChannelCount> amounts = {};

    if(m_bricks.empty())
    {
        return amounts;
    }

    // Trilinear between voxel centres (AccumulationShared.hlsli AccumulationSample).
    std::array<std::int32_t, 3> base;
    std::array<float, 3> fraction;

    for(int axis = 0; axis < 3; ++axis)
    {
        const float voxel = position[axis] / VoxelSize - 0.5f;

        if(!std::isfinite(voxel) || std::fabs(voxel) > 1.0e9f)
        {
            return amounts;
        }

        const float floored = std::floor(voxel);
        base[axis] = static_cast<std::int32_t>(floored);
        fraction[axis] = voxel - floored;
    }

    std::array<float, 8> dryBytes = {};
    std::array<float, 8> snowBytes = {};

    for(int corner = 0; corner < 8; ++corner)
    {
        const std::int32_t x = base[0] + (corner & 1);
        const std::int32_t y = base[1] + ((corner >> 1) & 1);
        const std::int32_t z = base[2] + ((corner >> 2) & 1);
        const float weight = ((corner & 1) ? fraction[0] : 1.0f - fraction[0]) *
            (((corner >> 1) & 1) ? fraction[1] : 1.0f - fraction[1]) * (((corner >> 2) & 1) ? fraction[2] : 1.0f - fraction[2]);
        const std::uint32_t dry = VoxelAt(x, y, z, false);
        const std::uint32_t snow = VoxelAt(x, y, z, true);

        for(std::size_t channel = 0; channel < 4; ++channel)
        {
            amounts[channel] += weight * static_cast<float>((dry >> (8 * channel)) & 0xFFu);
        }

        amounts[4] += weight * static_cast<float>(snow & 0xFFu);
        amounts[5] += weight * static_cast<float>((snow >> 8) & 0xFFu);
    }

    for(std::size_t channel = 0; channel < ChannelCount; ++channel)
    {
        // Wetness spans 0-2 (above 1: standing water).
        amounts[channel] /= channel == static_cast<std::size_t>(Channel::Wet) ? 127.5f : 255.0f;
    }

    return amounts;
}

BrickSet Store::CopyOwner(std::uint32_t owner) const
{
    BrickSet copy;
    const auto found = m_byOwner.find(owner);

    if(found == m_byOwner.end())
    {
        return copy;
    }

    for(const std::uint64_t key : found->second)
    {
        const Brick& brick = m_bricks.at(key);
        Brick& copied = copy[key];
        copied.dry = brick.dry;

        if(brick.snow)
        {
            copied.snow = std::make_unique<Page>(*brick.snow);
        }
    }

    return copy;
}

std::vector<std::uint64_t> Store::KeysTouchedBy(std::span<const Splat> splats)
{
    std::vector<std::uint64_t> keys;

    for(const Splat& splat : splats)
    {
        QuantizedSplat quantized;

        if(!Quantize(splat, quantized))
        {
            continue;
        }

        std::array<std::int32_t, 3> low;
        std::array<std::int32_t, 3> high;
        SplatVoxelBounds(quantized, low, high);

        for(std::int32_t brickZ = low[2] >> BrickVoxelsLog2; brickZ <= (high[2] >> BrickVoxelsLog2); ++brickZ)
        {
            for(std::int32_t brickY = low[1] >> BrickVoxelsLog2; brickY <= (high[1] >> BrickVoxelsLog2); ++brickY)
            {
                for(std::int32_t brickX = low[0] >> BrickVoxelsLog2; brickX <= (high[0] >> BrickVoxelsLog2); ++brickX)
                {
                    std::uint64_t key = 0;

                    if(BrickKey(brickX, brickY, brickZ, key))
                    {
                        keys.push_back(key);
                    }
                }
            }
        }
    }

    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

BrickSet Store::CopyBricks(std::span<const std::uint64_t> keys) const
{
    BrickSet copy;

    for(const std::uint64_t key : keys)
    {
        const Brick* brick = FindBrick(key);

        if(!brick)
        {
            continue;
        }

        Brick& copied = copy[key];
        copied.dry = brick->dry;

        if(brick->snow)
        {
            copied.snow = std::make_unique<Page>(*brick->snow);
        }
    }

    return copy;
}

void Store::ReplaceBricks(std::uint32_t owner, std::span<const std::uint64_t> keys, const BrickSet& bricks)
{
    for(const std::uint64_t key : keys)
    {
        const bool existed = FindBrick(key) != nullptr;
        EraseBrick(key);
        const auto replacement = bricks.find(key);

        if(replacement == bricks.end())
        {
            // Gone now: the GPU drops it (a brick it never had needs nothing).
            m_uploads.erase(key);

            if(existed)
            {
                m_removed.insert(key);
            }

            continue;
        }

        const std::uint32_t pages = replacement->second.snow ? 2u : 1u;

        if(PageCount() + pages > PageCap)
        {
            ++m_bricksDropped;
            m_uploads.erase(key);
            m_removed.insert(key);
            continue;
        }

        Brick& brick = m_bricks[key];
        brick.dry = replacement->second.dry;

        if(replacement->second.snow)
        {
            brick.snow = std::make_unique<Page>(*replacement->second.snow);
            ++m_snowPages;
        }

        m_ownerOf[key] = owner;
        m_byOwner[owner].insert(key);
        m_removed.erase(key);
        m_uploads.insert(key);
    }
}

std::vector<std::uint32_t> Store::Owners() const
{
    std::vector<std::uint32_t> owners;

    for(const auto& [owner, keys] : m_byOwner)
    {
        owners.push_back(owner);
    }

    return owners;
}

std::size_t Store::OwnerBrickCount(std::uint32_t owner) const
{
    const auto found = m_byOwner.find(owner);
    return found == m_byOwner.end() ? 0u : found->second.size();
}

void Store::TakeFrame(FrameInput& frame)
{
    frame = {};
    frame.reset = m_reset;

    // Stage 1: touched bricks that emptied give their pages back.
    for(const std::uint64_t key : m_touchedOrder)
    {
        const auto found = m_bricks.find(key);

        if(found == m_bricks.end())
        {
            continue;
        }

        Brick& brick = found->second;

        if(brick.snow && PageEmpty(*brick.snow))
        {
            brick.snow.reset();
            --m_snowPages;
        }

        if(!brick.snow && PageEmpty(brick.dry))
        {
            EraseBrick(key);
        }
    }

    // Stage 2: what the renderer does with each touched brick.
    std::vector<std::uint64_t> uploads(m_uploads.begin(), m_uploads.end());
    std::unordered_set<std::uint64_t> removed = m_removed;
    std::unordered_set<std::uint64_t> snowRemoved;

    for(const std::uint64_t key : m_touchedOrder)
    {
        const Touched& touched = m_touched.at(key);
        const Brick* brick = FindBrick(key);

        // A brick loaded this frame goes whole, with every splat already in it.
        if(m_uploads.contains(key))
        {
            continue;
        }

        if(!brick)
        {
            if(touched.hadDry)
            {
                removed.insert(key);
            }

            continue;
        }

        if(!touched.hadDry || (brick->snow && !touched.hadSnow))
        {
            uploads.push_back(key);
            continue;
        }

        if(touched.hadSnow && !brick->snow)
        {
            snowRemoved.insert(key);
        }

        FrameInput::Job job;
        job.key = key;
        job.hasSnow = brick->snow != nullptr;
        job.firstSplat = static_cast<std::uint32_t>(frame.jobSplats.size());
        job.splatCount = static_cast<std::uint32_t>(touched.splats.size());
        frame.jobSplats.insert(frame.jobSplats.end(), touched.splats.begin(), touched.splats.end());
        frame.jobs.push_back(job);
    }

    // Stage 3: sorted lists (the same input every run).
    frame.removed.assign(removed.begin(), removed.end());
    frame.snowRemoved.assign(snowRemoved.begin(), snowRemoved.end());
    std::sort(frame.removed.begin(), frame.removed.end());
    std::sort(frame.snowRemoved.begin(), frame.snowRemoved.end());
    std::sort(uploads.begin(), uploads.end());
    uploads.erase(std::unique(uploads.begin(), uploads.end()), uploads.end());

    for(const std::uint64_t key : uploads)
    {
        if(FindBrick(key))
        {
            frame.uploads.push_back(key);
        }
    }

    frame.splats = std::move(m_frameSplats);

    m_reset = false;
    m_removed.clear();
    m_snowRemoved.clear();
    m_uploads.clear();
    m_frameSplats = {};
    m_touchedOrder.clear();
    m_touched.clear();
    m_splatsApplied = 0;
    m_splatsOverflowed = 0;
    m_bricksDropped = 0;
}

Store::Statistics Store::GetStatistics() const
{
    Statistics statistics;
    statistics.bricks = static_cast<std::uint32_t>(m_bricks.size());
    statistics.snowPages = m_snowPages;
    statistics.splatsApplied = m_splatsApplied;
    statistics.splatsOverflowed = m_splatsOverflowed;
    statistics.bricksDropped = m_bricksDropped;
    return statistics;
}

std::vector<std::byte> Store::Encode(const BrickSet& bricks, std::span<const std::byte> canvasSection)
{
    std::vector<std::uint64_t> keys;
    keys.reserve(bricks.size());

    for(const auto& [key, brick] : bricks)
    {
        keys.push_back(key);
    }

    std::sort(keys.begin(), keys.end());
    std::vector<std::byte> bytes;
    AppendWord(bytes, EncodingMagic);
    AppendWord(bytes, canvasSection.empty() ? EncodingVersion : EncodingVersionWithCanvases);
    AppendWord(bytes, static_cast<std::uint32_t>(keys.size()));

    for(const std::uint64_t key : keys)
    {
        const Brick& brick = bricks.at(key);
        AppendWord(bytes, static_cast<std::uint32_t>(key));
        AppendWord(bytes, static_cast<std::uint32_t>(key >> 32u));
        AppendWord(bytes, brick.snow ? EncodedSnowFlag : 0u);
        AppendPage(bytes, brick.dry);

        if(brick.snow)
        {
            AppendPage(bytes, *brick.snow);
        }
    }

    bytes.insert(bytes.end(), canvasSection.begin(), canvasSection.end());
    return bytes;
}

bool Store::Decode(std::span<const std::byte> bytes, BrickSet& bricks, std::string* error,
    std::span<const std::byte>* canvasSection)
{
    bricks.clear();

    if(canvasSection)
    {
        *canvasSection = {};
    }

    Reader reader{bytes};
    std::uint32_t magic = 0;
    std::uint32_t version = 0;
    std::uint32_t count = 0;

    const auto fail = [&](const char* message)
    {
        bricks.clear();

        if(error)
        {
            *error = message;
        }

        return false;
    };

    if(!reader.Word(magic) || !reader.Word(version) || !reader.Word(count) || magic != EncodingMagic)
    {
        return fail("not an accumulation brick file");
    }

    if(version != EncodingVersion && version != EncodingVersionWithCanvases)
    {
        return fail("an accumulation brick file of another version");
    }

    if(count > PoolPages)
    {
        return fail("more bricks than the pool holds");
    }

    for(std::uint32_t index = 0; index < count; ++index)
    {
        std::uint32_t low = 0;
        std::uint32_t high = 0;
        std::uint32_t flags = 0;

        if(!reader.Word(low) || !reader.Word(high) || !reader.Word(flags) || (flags & ~EncodedSnowFlag) != 0u)
        {
            return fail("a damaged brick header");
        }

        const std::uint64_t key = static_cast<std::uint64_t>(low) | (static_cast<std::uint64_t>(high) << 32u);
        Brick brick;

        if(!reader.PageWords(brick.dry))
        {
            return fail("a damaged brick page");
        }

        if((flags & EncodedSnowFlag) != 0u)
        {
            brick.snow = std::make_unique<Page>();

            if(!reader.PageWords(*brick.snow))
            {
                return fail("a damaged snow page");
            }
        }

        if(!bricks.emplace(key, std::move(brick)).second)
        {
            return fail("a brick listed twice");
        }
    }

    if(version == EncodingVersionWithCanvases)
    {
        // The canvas section's own Decode checks it (CanvasStore::Decode).
        if(reader.offset == bytes.size())
        {
            return fail("a canvas section missing");
        }

        if(canvasSection)
        {
            *canvasSection = bytes.subspan(reader.offset);
        }

        return true;
    }

    if(reader.offset != bytes.size())
    {
        return fail("bytes after the last brick");
    }

    return true;
}
}
