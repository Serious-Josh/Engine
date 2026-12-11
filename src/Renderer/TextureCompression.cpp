#include "Renderer/TextureCompression.h"

#include "Core/JobPool.h"
#include "basisu_bc7e_scalar.h"

#include <DirectXTex.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace TextureCompressionEncoder
{
    namespace
    {
        size_t BlockBytes(TextureCompression compression)
        {
            return compression == TextureCompression::BC1 || compression == TextureCompression::BC4 ? 8 : 16;
        }

        // Block rows handed to one ParallelFor chunk. A 2048 level has 512 rows, so 8 rows give 64 chunks.
        constexpr size_t RowsPerChunk = 8;

        void EncodeBC7Level(const ImageMipLevel& level, bool perceptual, bool keepAlpha, TextureEncodeEffort effort,
            unsigned char* out)
        {
            static std::once_flag initialized;
            std::call_once(initialized, [] { bc7e_scalar::bc7e_compress_block_init(); });

            bc7e_scalar::bc7e_compress_block_params params{};
            if(effort == TextureEncodeEffort::Best)
            {
                bc7e_scalar::bc7e_compress_block_params_init_slow(&params, perceptual);
            }
            else
            {
                bc7e_scalar::bc7e_compress_block_params_init_veryfast(&params, perceptual);
            }

            const size_t blocksX = (std::max<size_t>)(1, (level.width + 3) / 4);
            const size_t blocksY = (std::max<size_t>)(1, (level.height + 3) / 4);
            const std::uint32_t forcedAlpha = keepAlpha ? 0u : 0xFF000000u; // RGB only unless alpha is data (see header).

            JobPool::Pool::Shared().ParallelFor(blocksY, RowsPerChunk, [&](size_t firstRow, size_t endRow)
            {
                std::vector<std::uint32_t> pixels(blocksX * 16);

                for(size_t row = firstRow; row < endRow; ++row)
                {
                    for(size_t bx = 0; bx < blocksX; ++bx)
                    {
                        for(unsigned y = 0; y < 4; ++y)
                        {
                            // Partial edge blocks repeat the last row/column.
                            const size_t sy = (std::min<size_t>)(row * 4 + y, level.height - 1);
                            for(unsigned x = 0; x < 4; ++x)
                            {
                                const size_t sx = (std::min<size_t>)(bx * 4 + x, level.width - 1);
                                std::uint32_t texel = 0;
                                std::memcpy(&texel, &level.pixels[(sy * level.width + sx) * 4], 4);
                                pixels[bx * 16 + y * 4 + x] = texel | forcedAlpha;
                            }
                        }
                    }

                    bc7e_scalar::bc7e_compress_blocks(static_cast<std::uint32_t>(blocksX),
                        reinterpret_cast<std::uint64_t*>(out + row * blocksX * 16), pixels.data(), &params);
                }
            });
        }

        void EncodeDirectXTexLevel(const ImageMipLevel& level, DXGI_FORMAT format, size_t blockBytes, unsigned char* out)
        {
            const size_t blocksX = (std::max<size_t>)(1, (level.width + 3) / 4);
            const size_t blocksY = (std::max<size_t>)(1, (level.height + 3) / 4);
            const size_t rowPitch = blocksX * blockBytes;

            const auto encode = [&](size_t firstRow, size_t endRow)
            {
                DirectX::Image band{};
                band.width = level.width;
                band.height = (std::min<size_t>)(level.height - firstRow * 4, (endRow - firstRow) * 4);
                band.format = DXGI_FORMAT_R8G8B8A8_UNORM;
                band.rowPitch = size_t(level.width) * 4;
                band.slicePitch = band.rowPitch * band.height;
                band.pixels = const_cast<std::uint8_t*>(level.pixels.data()) + firstRow * 4 * band.rowPitch;

                // BC1 would turn texels with alpha below one half into transparent black (punch-through mode), which
                // bleeds dark fringes into cut-out foliage. Masked opacity has its own map, so encode BC1 as opaque.
                std::vector<std::uint8_t> opaque;
                if(format == DXGI_FORMAT_BC1_UNORM)
                {
                    opaque.assign(band.pixels, band.pixels + band.slicePitch);
                    for(size_t texel = 3; texel < opaque.size(); texel += 4)
                    {
                        opaque[texel] = 255;
                    }
                    band.pixels = opaque.data();
                }

                DirectX::ScratchImage compressed;
                // UNORM in and out: the bits are stored as they are and the SRV picks sRGB sampling.
                if(FAILED(DirectX::Compress(band, format, DirectX::TEX_COMPRESS_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT,
                    compressed)) || !compressed.GetImage(0, 0, 0))
                {
                    throw std::runtime_error("DirectXTex compression failed.");
                }

                const DirectX::Image* result = compressed.GetImage(0, 0, 0);
                const size_t rows = (std::min)(endRow - firstRow, (result->height + 3) / 4);
                for(size_t row = 0; row < rows; ++row)
                {
                    std::memcpy(out + (firstRow + row) * rowPitch, result->pixels + row * result->rowPitch, rowPitch);
                }
            };

            // Levels below 4 texels on a side are one partial block row: encode them whole.
            if(level.width < 4 || level.height < 4 || level.height % 4 != 0)
            {
                encode(0, blocksY);
                return;
            }

            JobPool::Pool::Shared().ParallelFor(blocksY, RowsPerChunk, encode);
        }
    }

    bool CanCompress(unsigned width, unsigned height)
    {
        return width >= 4 && height >= 4 && width % 4 == 0 && height % 4 == 0;
    }

    DXGI_FORMAT ResourceFormat(TextureCompression compression)
    {
        switch(compression)
        {
        case TextureCompression::BC1: return DXGI_FORMAT_BC1_UNORM;
        case TextureCompression::BC4: return DXGI_FORMAT_BC4_UNORM;
        case TextureCompression::BC5: return DXGI_FORMAT_BC5_UNORM;
        case TextureCompression::BC7: return DXGI_FORMAT_BC7_UNORM;
        case TextureCompression::R16: return DXGI_FORMAT_R16_UNORM;
        default: return DXGI_FORMAT_R8G8B8A8_UNORM;
        }
    }

    DXGI_FORMAT ShaderFormat(TextureCompression compression, bool srgb)
    {
        switch(compression)
        {
        case TextureCompression::BC1: return srgb ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;
        case TextureCompression::BC7: return srgb ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;
        case TextureCompression::BC4: return DXGI_FORMAT_BC4_UNORM;
        case TextureCompression::BC5: return DXGI_FORMAT_BC5_UNORM;
        case TextureCompression::R16: return DXGI_FORMAT_R16_UNORM;
        default: return srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        }
    }

    bool Compress(const ImageMipChain& mips, TextureCompression compression, bool srgb, TextureEncodeEffort effort,
        ProjectTextureInterpretation interpretation, PreparedProjectTexture& prepared, std::string& error)
    {
        try
        {
            if(compression == TextureCompression::Uncompressed || mips.levels.empty() ||
               !CanCompress(mips.levels.front().width, mips.levels.front().height))
            {
                throw std::runtime_error("Texture size or compression cannot be block-compressed.");
            }

            PreparedProjectTexture result;
            result.width = mips.levels.front().width;
            result.height = mips.levels.front().height;
            result.interpretation = interpretation;
            result.resourceFormat = ResourceFormat(compression);
            result.srvFormat = ShaderFormat(compression, srgb);
            const size_t blockBytes = BlockBytes(compression);

            size_t total = 0;
            for(const auto& level : mips.levels)
            {
                const size_t rowPitch = (std::max<size_t>)(1, (level.width + 3) / 4) * blockBytes;
                const size_t slice = rowPitch * (std::max<size_t>)(1, (level.height + 3) / 4);
                result.subresources.push_back({total, rowPitch, slice});
                total += slice;
            }
            result.pixels.resize(total);

            for(size_t index = 0; index < mips.levels.size(); ++index)
            {
                const auto& level = mips.levels[index];
                if(level.pixels.size() != size_t(level.width) * level.height * 4)
                {
                    throw std::runtime_error("Invalid mip level layout.");
                }
                unsigned char* out = result.pixels.data() + result.subresources[index].offset;

                if(compression == TextureCompression::BC7)
                {
                    EncodeBC7Level(level, srgb, TextureInterpretationUsesAlpha(interpretation), effort, out);
                }
                else
                {
                    EncodeDirectXTexLevel(level, result.resourceFormat, blockBytes, out);
                }
            }

            prepared = std::move(result);
            return true;
        }
        catch(const std::exception& exception)
        {
            error = exception.what();
            return false;
        }
    }
}
