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

// Size and depth of an image source without decoding it (stb formats and DDS).
struct ImageInfo
{
    unsigned int width = 0;
    unsigned int height = 0;
    // 1 grey, 2 grey + alpha (stb) or two-channel (DDS), 3 RGB, 4 RGBA.
    unsigned int channels = 0;
    bool sixteenBit = false;
};

class ImageLoader
{
    public:
    // Load and LoadGray16 also read DDS files (any 2D format DirectXTex reads: block compressed ones are decompressed,
    // uncompressed ones such as Substance Designer's R16G16B16A16 and R16 exports are converted keeping their values).
    // One-channel DDS formats are copied to RGB like stb's grey images.
    static bool Load(
      const std::filesystem::path& path,
      ImageData& image);
    static bool LoadHDR(
        const std::filesystem::path& path,
        HDRImageData& image);
    // LoadHDR from a file's bytes held in memory (custom sky: celestial textures cooked into packaged games).
    static bool LoadHDRFromMemory(
        const std::vector<std::uint8_t>& bytes,
        HDRImageData& image);
    // The red (grey) channel at 16 bits.
    static bool LoadGray16(
        const std::filesystem::path& path,
        Gray16ImageData& image);
    static bool Info(
        const std::filesystem::path& path,
        ImageInfo& info);
    // A 2D DDS whose format is not block compressed: it goes through the same mip/compression path as PNG.
    // Reads only the header.
    static bool IsUncompressedDDS(
        const std::filesystem::path& path);
    static bool GenerateMipChain(
        const ImageData& source,
        MipFilterMode filterMode,
        ImageMipChain& output);
};
