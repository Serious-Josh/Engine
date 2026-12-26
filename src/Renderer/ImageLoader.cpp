#include "ImageLoader.h"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <DirectXTex.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <limits>
#include <string>

namespace
{
    float SRGBToLinear(float value)
    {
        if (value <= 0.04045f)
        {
            return value / 12.92f;
        }

        return std::pow((value + 0.055f) / 1.055f, 2.4f);
    }

    float LinearToSRGB(float value)
    {
        value = std::clamp(value, 0.0f, 1.0f);

        if (value <= 0.0031308f)
        {
            return value * 12.92f;
        }

        return 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
    }

    unsigned char FloatToByte(float value)
    {
        value = std::clamp(value, 0.0f, 1.0f);

        return static_cast<unsigned char>(std::round(value * 255.0f));
    }

    bool HasDDSExtension(const std::filesystem::path& path)
    {
        std::wstring extension = path.extension().wstring();

        for(wchar_t& character : extension)
        {
            character = static_cast<wchar_t>(std::towlower(character));
        }

        return extension == L".dds";
    }

    bool Usable2D(const DirectX::TexMetadata& metadata)
    {
        return metadata.dimension == DirectX::TEX_DIMENSION_TEXTURE2D && metadata.arraySize == 1 && metadata.depth == 1 &&
            !metadata.IsCubemap() && metadata.width > 0 && metadata.height > 0 && metadata.width <= 16384 &&
            metadata.height <= 16384 && metadata.mipLevels > 0;
    }

    unsigned int DDSChannels(DXGI_FORMAT format)
    {
        switch(DirectX::MakeTypeless(format))
        {
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_BC4_TYPELESS:
            return 1;
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_BC5_TYPELESS:
            return 2;
        default:
            return DirectX::HasAlpha(format) ? 4 : 3;
        }
    }

    // Mip 0 of a DDS file as `target` (R8G8B8A8_UNORM or R16_UNORM), keeping the stored values: an sRGB source is read
    // as its linear twin so no gamma conversion happens (whether values are sRGB is the material slot's business).
    // Several channels to one uses DirectXTex's grey (luminance), like stbi_load_16 asked for one channel.
    // FORCE_NON_WIC: no WIC, so no COM needed on import/streaming worker threads.
    bool DecodeDDS(const std::filesystem::path& path, DXGI_FORMAT target, DirectX::ScratchImage& output,
        unsigned int& sourceChannels)
    {
        DirectX::TexMetadata metadata{};
        DirectX::ScratchImage loaded;

        if(FAILED(DirectX::LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, &metadata, loaded)) || !Usable2D(metadata) ||
           !loaded.GetImage(0, 0, 0))
        {
            return false;
        }

        sourceChannels = DDSChannels(metadata.format);
        DirectX::ScratchImage decompressed;
        DirectX::Image source = *loaded.GetImage(0, 0, 0);

        if(DirectX::IsCompressed(source.format))
        {
            source.format = DirectX::MakeLinear(source.format);

            if(FAILED(DirectX::Decompress(source, DXGI_FORMAT_UNKNOWN, decompressed)) || !decompressed.GetImage(0, 0, 0))
            {
                return false;
            }

            source = *decompressed.GetImage(0, 0, 0);
        }

        source.format = DirectX::MakeLinear(source.format);

        if(source.format == target)
        {
            return SUCCEEDED(output.InitializeFromImage(source));
        }

        return SUCCEEDED(DirectX::Convert(source, target, DirectX::TEX_FILTER_FORCE_NON_WIC, DirectX::TEX_THRESHOLD_DEFAULT,
            output)) && output.GetImage(0, 0, 0);
    }

    bool LoadDDS(const std::filesystem::path& path, ImageData& image)
    {
        DirectX::ScratchImage converted;
        unsigned int channels = 0;

        if(!DecodeDDS(path, DXGI_FORMAT_R8G8B8A8_UNORM, converted, channels))
        {
            return false;
        }

        const DirectX::Image& top = *converted.GetImage(0, 0, 0);
        image.width = static_cast<unsigned int>(top.width);
        image.height = static_cast<unsigned int>(top.height);
        image.channels = 4;
        image.pixels.resize(static_cast<size_t>(image.width) * image.height * 4);

        for(size_t row = 0; row < image.height; ++row)
        {
            std::memcpy(image.pixels.data() + row * image.width * 4, top.pixels + row * top.rowPitch,
                static_cast<size_t>(image.width) * 4);
        }

        // DirectXTex expands one channel to (r, 0, 0, 1); stb expands grey to (g, g, g, 1).
        if(channels == 1)
        {
            for(size_t texel = 0; texel < image.pixels.size(); texel += 4)
            {
                image.pixels[texel + 1] = image.pixels[texel];
                image.pixels[texel + 2] = image.pixels[texel];
            }
        }

        return true;
    }
}

bool ImageLoader::Load(
    const std::filesystem::path& path,
    ImageData& image)
{
    if(HasDDSExtension(path))
    {
        return LoadDDS(path, image);
    }

    int width = 0;
    int height = 0;
    int channels = 0;

    unsigned char* pixels = stbi_load(path.string().c_str(), &width, &height, &channels, 4);

    if (!pixels)
    {
        return false;
    }

    image.width = static_cast<unsigned int>(width);

    image.height = static_cast<unsigned int>(height);
    image.channels = 4;

    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;

    image.pixels.assign(pixels, pixels + pixelCount);

    stbi_image_free(pixels);

    return true;
}

bool ImageLoader::LoadHDR(
    const std::filesystem::path& path,
    HDRImageData& image)
{
    int width = 0;
    int height = 0;
    int channels = 0;

    if(!stbi_info(path.string().c_str(),&width,&height,&channels) || width<=0 || height<=0 || width>8192 || height>8192 ||
        static_cast<std::uint64_t>(width)*height>8*1024*1024) return false;
    float* pixels = stbi_loadf(path.string().c_str(), &width, &height, &channels, 4);

    if (!pixels)
    {
        return false;
    }

    image.width = static_cast<unsigned int>(width);
    image.height = static_cast<unsigned int>(height);

    image.channels = 4;

    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;

    image.pixels.assign(pixels, pixels + pixelCount);

    stbi_image_free(pixels);

    return true;
}

bool ImageLoader::LoadHDRFromMemory(
    const std::vector<std::uint8_t>& bytes,
    HDRImageData& image)
{
    int width = 0;
    int height = 0;
    int channels = 0;

    if(bytes.empty() || bytes.size() > static_cast<std::size_t>(INT_MAX))
    {
        return false;
    }

    const stbi_uc* data = bytes.data();
    const int length = static_cast<int>(bytes.size());

    if(!stbi_info_from_memory(data, length, &width, &height, &channels) || width <= 0 || height <= 0 || width > 8192 ||
        height > 8192 || static_cast<std::uint64_t>(width) * height > 8 * 1024 * 1024)
    {
        return false;
    }

    float* pixels = stbi_loadf_from_memory(data, length, &width, &height, &channels, 4);

    if(!pixels)
    {
        return false;
    }

    image.width = static_cast<unsigned int>(width);
    image.height = static_cast<unsigned int>(height);
    image.channels = 4;
    image.pixels.assign(pixels, pixels + static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    stbi_image_free(pixels);
    return true;
}

bool ImageLoader::LoadGray16(
    const std::filesystem::path& path,
    Gray16ImageData& image)
{
    if(HasDDSExtension(path))
    {
        DirectX::ScratchImage converted;
        unsigned int channels = 0;

        if(!DecodeDDS(path, DXGI_FORMAT_R16_UNORM, converted, channels))
        {
            return false;
        }

        const DirectX::Image& top = *converted.GetImage(0, 0, 0);
        image.width = static_cast<unsigned int>(top.width);
        image.height = static_cast<unsigned int>(top.height);
        image.pixels.resize(static_cast<size_t>(image.width) * image.height);

        for(size_t row = 0; row < image.height; ++row)
        {
            std::memcpy(image.pixels.data() + row * image.width, top.pixels + row * top.rowPitch,
                static_cast<size_t>(image.width) * sizeof(std::uint16_t));
        }

        return true;
    }

    int width = 0;
    int height = 0;
    int channels = 0;

    // stbi_load_16 widens 8-bit sources; asked for one channel, it returns the grey value (luminance for color sources).
    stbi_us* pixels = stbi_load_16(path.string().c_str(), &width, &height, &channels, 1);

    if(!pixels)
    {
        return false;
    }

    image.width = static_cast<unsigned int>(width);
    image.height = static_cast<unsigned int>(height);
    image.pixels.assign(pixels, pixels + static_cast<size_t>(width) * static_cast<size_t>(height));
    stbi_image_free(pixels);
    return true;
}

bool ImageLoader::Info(
    const std::filesystem::path& path,
    ImageInfo& info)
{
    info = {};

    if(HasDDSExtension(path))
    {
        DirectX::TexMetadata metadata{};

        if(FAILED(DirectX::GetMetadataFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, metadata)) || !Usable2D(metadata))
        {
            return false;
        }

        info.width = static_cast<unsigned int>(metadata.width);
        info.height = static_cast<unsigned int>(metadata.height);
        info.channels = DDSChannels(metadata.format);
        info.sixteenBit = !DirectX::IsCompressed(metadata.format) && DirectX::BitsPerColor(metadata.format) > 8;
        return true;
    }

    const std::string narrow = path.string();
    int width = 0;
    int height = 0;
    int channels = 0;

    if(!stbi_info(narrow.c_str(), &width, &height, &channels) || width <= 0 || height <= 0)
    {
        return false;
    }

    info.width = static_cast<unsigned int>(width);
    info.height = static_cast<unsigned int>(height);
    info.channels = static_cast<unsigned int>(channels);
    info.sixteenBit = stbi_is_16_bit(narrow.c_str()) != 0;
    return true;
}

bool ImageLoader::IsUncompressedDDS(
    const std::filesystem::path& path)
{
    if(!HasDDSExtension(path))
    {
        return false;
    }

    DirectX::TexMetadata metadata{};
    return SUCCEEDED(DirectX::GetMetadataFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, metadata)) &&
        Usable2D(metadata) && !DirectX::IsCompressed(metadata.format);
}

bool ImageLoader::GenerateMipChain(
    const ImageData& source,
    MipFilterMode filterMode,
    ImageMipChain& output)
{
    output.levels.clear();

    if (source.width == 0 || source.height == 0)
    {
        return false;
    }

    const size_t width = source.width;
    const size_t height = source.height;

    if (width > (std::numeric_limits<size_t>::max)() / height / 4)
    {
        return false;
    }

    const size_t expectedSize = width * height * 4;

    if (source.pixels.size() != expectedSize)
    {
        return false;
    }

    ImageMipLevel baseLevel{};

    baseLevel.width = source.width;
    baseLevel.height = source.height;
    baseLevel.pixels = source.pixels;

    output.levels.push_back(std::move(baseLevel));

    while (output.levels.back().width > 1 || output.levels.back().height > 1)
    {
        const ImageMipLevel& previous = output.levels.back();

        ImageMipLevel next{};
        next.width = std::max(1u, previous.width / 2);
        next.height = std::max(1u, previous.height / 2);
        next.pixels.resize(static_cast<size_t>(next.width) * next.height * 4);

        for (unsigned int y = 0; y < next.height; ++y)
        {
            for (unsigned int x = 0; x < next.width; ++x)
            {
                float accumulated[4] = {};

                unsigned int sampleCount = 0;

                for (unsigned int dy = 0; dy < 2; ++dy)
                {
                    for (unsigned int dx = 0; dx < 2; ++dx)
                    {
                        const unsigned int sx = std::min(x * 2 + dx, previous.width - 1);

                        const unsigned int sy = std::min(y * 2 + dy, previous.height - 1);

                        const size_t sourceIndex = (static_cast<size_t>(sy) * previous.width + sx) * 4;

                        const unsigned char* pixel = previous.pixels.data() + sourceIndex;

                        if (filterMode == MipFilterMode::NormalMap)
                        {
                            accumulated[0] += pixel[0] / 255.0f * 2.0f - 1.0f;

                            accumulated[1] += pixel[1] / 255.0f * 2.0f - 1.0f;
                            accumulated[2] += pixel[2] / 255.0f * 2.0f - 1.0f;
                        }
                        else
                        {
                            for (unsigned int channel = 0; channel < 3; ++channel)
                            {

                                float value = pixel[channel] / 255.0f;

                                if (filterMode == MipFilterMode::SRGBColor)
                                {
                                    value = SRGBToLinear(value);
                                }

                                accumulated[channel] += value;
                            }
                        }

                        accumulated[3] += pixel[3] / 255.0f;

                        ++sampleCount;
                    }
                }

                const float inverseCount = 1.0f / sampleCount;

                for (float& value : accumulated)
                {
                    value *= inverseCount;
                }

                if (filterMode == MipFilterMode::NormalMap)
                {
                    const float lengthSquared = accumulated[0] * accumulated[0] + accumulated[1] * accumulated[1] +

                                                accumulated[2] * accumulated[2];

                    if (lengthSquared > 1e-12f)
                    {
                        const float inverseLength = 1.0f / std::sqrt(lengthSquared);

                        accumulated[0] *= inverseLength;
                        accumulated[1] *= inverseLength;
                        accumulated[2] *= inverseLength;
                    }
                    else
                    {
                        accumulated[0] = 0.0f;
                        accumulated[1] = 0.0f;
                        accumulated[2] = 1.0f;
                    }

                    for (unsigned int channel = 0; channel < 3; ++channel)
                    {
                        accumulated[channel] = accumulated[channel] * 0.5f + 0.5f;
                    }
                }

                else if (filterMode == MipFilterMode::SRGBColor)
                {
                    for (unsigned int channel = 0; channel < 3; ++channel)
                    {
                        accumulated[channel] = LinearToSRGB(accumulated[channel]);
                    }
                }

                const size_t destinationIndex = (static_cast<size_t>(y) * next.width + x) * 4;

                for (unsigned int channel = 0; channel < 4; ++channel)
                {
                    next.pixels[destinationIndex + channel] = FloatToByte(accumulated[channel]);
                }
            }
        }

        output.levels.push_back(std::move(next));
    }

    return true;
}
