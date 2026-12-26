#include "Renderer/AreaLightTextures.h"

#include "Core/Log.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/ImageLoader.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <system_error>
#include <vector>

namespace
{
    constexpr D3D12_RESOURCE_STATES AreaTextureShaderRead =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    // IEEE half from float (round to nearest even; overflow to the largest finite half, NaN to 0).
    std::uint16_t ToHalf(float value)
    {
        if(!std::isfinite(value))
        {
            return value > 0.0f ? 0x7BFFu : 0u;
        }

        std::uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        const std::uint32_t sign = (bits >> 16) & 0x8000u;
        bits &= 0x7FFFFFFFu;

        if(bits >= 0x477FE000u)
        {
            return static_cast<std::uint16_t>(sign | 0x7BFFu);
        }

        if(bits < 0x38800000u)
        {
            // Subnormal half (or zero).
            if(bits < 0x33000000u)
            {
                return static_cast<std::uint16_t>(sign);
            }

            const std::uint32_t exponent = bits >> 23;
            const std::uint32_t mantissa = (bits & 0x7FFFFFu) | 0x800000u;
            const std::uint32_t shift = 126u - exponent;
            std::uint32_t half = mantissa >> shift;
            const std::uint32_t remainder = mantissa & ((1u << shift) - 1u);
            const std::uint32_t halfway = 1u << (shift - 1u);

            if(remainder > halfway || (remainder == halfway && (half & 1u)))
            {
                ++half;
            }

            return static_cast<std::uint16_t>(sign | half);
        }

        std::uint32_t half = ((bits - 0x38000000u) >> 13);
        const std::uint32_t remainder = bits & 0x1FFFu;

        if(remainder > 0x1000u || (remainder == 0x1000u && (half & 1u)))
        {
            ++half;
        }

        return static_cast<std::uint16_t>(sign | half);
    }

    struct Level
    {
        unsigned int width = 0;
        unsigned int height = 0;
        std::vector<float> pixels; // RGBA.
    };

    // A box-filtered half-size level (odd sizes fold their last row and column into the previous texel).
    Level Downsample(const Level& source)
    {
        Level level;
        level.width = (std::max)(1u, source.width / 2u);
        level.height = (std::max)(1u, source.height / 2u);
        level.pixels.assign(std::size_t(level.width) * level.height * 4u, 0.0f);
        std::vector<float> weight(std::size_t(level.width) * level.height, 0.0f);

        for(unsigned int y = 0; y < source.height; ++y)
        {
            const unsigned int ty = (std::min)(y * level.height / source.height, level.height - 1u);

            for(unsigned int x = 0; x < source.width; ++x)
            {
                const unsigned int tx = (std::min)(x * level.width / source.width, level.width - 1u);
                const std::size_t target = std::size_t(ty) * level.width + tx;
                const float* texel = &source.pixels[(std::size_t(y) * source.width + x) * 4u];

                for(int channel = 0; channel < 4; ++channel)
                {
                    level.pixels[target * 4u + channel] += texel[channel];
                }

                weight[target] += 1.0f;
            }
        }

        for(std::size_t texel = 0; texel < weight.size(); ++texel)
        {
            for(int channel = 0; channel < 4; ++channel)
            {
                level.pixels[texel * 4u + channel] /= (std::max)(weight[texel], 1.0f);
            }
        }

        return level;
    }
}

const AreaLightTextures::Entry& AreaLightTextures::Resolve(ID3D12Device* device, DescriptorHeap& descriptorHeap,
    ID3D12GraphicsCommandList* commandList, UploadBuffer& upload, const std::filesystem::path& root,
    const std::string& relativePath)
{
    return Resolve(device, descriptorHeap, commandList, upload, root, relativePath, Options{});
}

const AreaLightTextures::Entry& AreaLightTextures::Resolve(ID3D12Device* device, DescriptorHeap& descriptorHeap,
    ID3D12GraphicsCommandList* commandList, UploadBuffer& upload, const std::filesystem::path& root,
    const std::string& relativePath, const Options& options)
{
    if(relativePath.empty() || !device || !commandList)
    {
        return m_invalid;
    }

    const std::filesystem::path path = root.empty() ? std::filesystem::path(relativePath) :
        root / std::filesystem::path(relativePath);
    const std::string label = options.label ? options.label : "Area light source texture";
    const bool defaultOptions = !options.keepLuminance && !options.load && label == "Area light source texture";
    // Area lights keep their key (the path); other users of the cache are keyed apart.
    const std::string key = defaultOptions ? relativePath : label + (options.keepLuminance ? "|L|" : "|") + relativePath;
    std::error_code error;
    // A cooked texture never changes; a file is read again when its time changes.
    const std::filesystem::file_time_type writeTime = options.load ? std::filesystem::file_time_type{} :
        std::filesystem::last_write_time(path, error);
    const auto found = m_slots.find(key);

    // A changed file is read again (the old texture stays alive until the renderer shuts down, so in-flight frames keep it).
    if(found != m_slots.end() && (error || found->second.writeTime == writeTime))
    {
        return found->second.entry;
    }

    Slot slot;
    slot.writeTime = writeTime;
    HDRImageData image;

    const bool loaded = options.load ? options.load(image) : !error && ImageLoader::LoadHDR(path, image);

    if(!loaded || image.width == 0 || image.height == 0 || image.pixels.size() < std::size_t(image.width) * image.height * 4u)
    {
        Log::Warning(label + " " + path.string() + " could not be read; the light is untextured.");
        Slot& stored = m_slots[key];
        stored.entry = Entry{};
        stored.writeTime = writeTime;
        return stored.entry;
    }

    Level base;
    base.width = image.width;
    base.height = image.height;
    base.pixels = std::move(image.pixels);

    for(float& value : base.pixels)
    {
        value = std::isfinite(value) ? (std::max)(value, 0.0f) : 0.0f;
    }

    while(base.width > MaximumSize || base.height > MaximumSize)
    {
        base = Downsample(base);
    }

    std::vector<Level> levels;
    levels.push_back(std::move(base));

    while(levels.back().width > 1u || levels.back().height > 1u)
    {
        levels.push_back(Downsample(levels.back()));
    }

    // The exact average of the base level (the 1 x 1 mip equals it up to the box filter's folding).
    double sum[3] = {};

    for(std::size_t texel = 0; texel < std::size_t(levels.front().width) * levels.front().height; ++texel)
    {
        for(int channel = 0; channel < 3; ++channel)
        {
            sum[channel] += levels.front().pixels[texel * 4u + channel];
        }
    }

    const double texels = double(levels.front().width) * levels.front().height;
    const double average[3] = {sum[0] / texels, sum[1] / texels, sum[2] / texels};
    // Rec.709 / sRGB luminance, the working space's (Photometry::Luminance).
    const double luminance = 0.2126 * average[0] + 0.7152 * average[1] + 0.0722 * average[2];

    if(!(luminance > 1.0e-8) || !std::isfinite(luminance))
    {
        Log::Warning(label + " " + path.string() + " is black; the light is untextured.");
        Slot& stored = m_slots[key];
        stored.entry = Entry{};
        stored.writeTime = writeTime;
        return stored.entry;
    }

    auto texture = std::make_unique<Texture>();
    const unsigned int mipLevels = static_cast<unsigned int>(levels.size());

    if(!texture->InitializeMipmapped(device, levels.front().width, levels.front().height, mipLevels,
        DXGI_FORMAT_R16G16B16A16_FLOAT) || !texture->CreateSRV(device, descriptorHeap))
    {
        Log::Warning(label + " " + path.string() + " could not be created; the light is untextured.");
        return m_invalid;
    }

    texture->GetResource()->SetName(defaultOptions ? L"Area Light Source Texture" : L"Celestial Texture");

    for(unsigned int mip = 0; mip < mipLevels; ++mip)
    {
        const Level& level = levels[mip];
        const std::size_t rowBytes = std::size_t(level.width) * 8u;
        const std::size_t pitch = (rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) / D3D12_TEXTURE_DATA_PITCH_ALIGNMENT *
            D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
        std::vector<std::uint16_t> staged(pitch / 2u * level.height, 0u);

        for(unsigned int y = 0; y < level.height; ++y)
        {
            for(unsigned int x = 0; x < level.width * 4u; ++x)
            {
                staged[pitch / 2u * y + x] = ToHalf(level.pixels[std::size_t(y) * level.width * 4u + x]);
            }
        }

        UploadLocation location;

        if(upload.Allocate(staged.data(), staged.size() * sizeof(std::uint16_t), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,
            location) == 0 || !location.resource)
        {
            Log::Warning(label + " " + path.string() + " could not be uploaded this frame.");
            texture->Shutdown();
            return m_invalid;
        }

        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = location.resource;
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint.Offset = location.offset;
        source.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        source.PlacedFootprint.Footprint.Width = level.width;
        source.PlacedFootprint.Footprint.Height = level.height;
        source.PlacedFootprint.Footprint.Depth = 1;
        source.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(pitch);
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = texture->GetResource();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = mip;
        commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    }

    texture->Transition(commandList, AreaTextureShaderRead);
    slot.entry.valid = true;
    slot.entry.descriptorIndex = texture->GetDescriptorIndex();
    slot.entry.maximumMip = mipLevels - 1u;

    for(int channel = 0; channel < 3; ++channel)
    {
        slot.entry.average[channel] = float(average[channel]);
    }

    slot.entry.averageLuminance = float(luminance);
    slot.entry.width = levels.front().width;
    slot.entry.height = levels.front().height;

    if(options.keepLuminance)
    {
        auto texelLuminance = std::make_shared<std::vector<float>>(std::size_t(slot.entry.width) * slot.entry.height);

        for(std::size_t texel = 0; texel < texelLuminance->size(); ++texel)
        {
            const float* rgb = &levels.front().pixels[texel * 4u];
            (*texelLuminance)[texel] = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
        }

        slot.entry.luminance = std::move(texelLuminance);
    }

    slot.texture = std::move(texture);

    // A replaced texture is kept (frames in flight may read it); only its entry changes.
    if(found != m_slots.end() && found->second.texture)
    {
        m_retired.push_back(std::move(found->second.texture));
    }

    Slot& stored = m_slots[key];
    stored = std::move(slot);
    return stored.entry;
}

void AreaLightTextures::Shutdown()
{
    for(auto& [path, slot] : m_slots)
    {
        if(slot.texture)
        {
            slot.texture->Shutdown();
        }
    }

    for(auto& texture : m_retired)
    {
        texture->Shutdown();
    }

    m_slots.clear();
    m_retired.clear();
}
