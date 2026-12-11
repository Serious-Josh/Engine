#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

struct ImageData
{
    unsigned int width = 0;
    unsigned int height = 0;
    unsigned int channels = 0;

    std::vector<unsigned char> pixels;
};

struct ImageMipLevel
{
    unsigned int width = 0;
    unsigned int height = 0;

    std::vector<unsigned char> pixels;
};

struct ImageMipChain
{
    std::vector<ImageMipLevel> levels;
};

enum class MipFilterMode
{
    SRGBColor,
    NormalMap,
    LinearData
};

// One channel at 16 bits (close-range displacement's 16-bit heights). 8-bit sources are widened (v * 257).
struct Gray16ImageData
{
    unsigned int width = 0;
    unsigned int height = 0;

    std::vector<std::uint16_t> pixels;
};

struct HDRImageData
{
    unsigned int width = 0;
    unsigned int height = 0;
    unsigned int channels = 0;

    std::vector<float> pixels;
};

class ImageLoader
{
    public:
    static bool Load(
      const std::filesystem::path& path,
      ImageData& image);
    static bool LoadHDR(
        const std::filesystem::path& path,
        HDRImageData& image);
    // The red (grey) channel at 16 bits.
    static bool LoadGray16(
        const std::filesystem::path& path,
        Gray16ImageData& image);
    static bool GenerateMipChain(
        const ImageData& source,
        MipFilterMode filterMode,
        ImageMipChain& output);
};
