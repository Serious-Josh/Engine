#include "Scene/SceneSwitchTiming.h"
#include "Core/StreamingIO.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/ProjectTextureLoader.h"
#include "Renderer/CopyUploadRing.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/ResourceUploader.h"
#include "Renderer/TextureMemoryAllocator.h"
#include "Renderer/ImageLoader.h"
#include "Renderer/DDSLoader.h"
#include "Renderer/OpacityTexturePreparation.h"
#include "Renderer/TextureCompression.h"
#include "Renderer/Preview/MaterialThumbnailValidation.h"
#include "assets/TextureImportSettings.h"
#include "stb_image.h"
#include <iostream>
#include <algorithm>
#include <array>
#include <fstream>
#include <cctype>
#include <limits>
#include <stdexcept>
#include <utility>
#include <cstring>
#include <exception>

namespace
{
    bool Validate(const PreparedProjectTexture& image)
    {
        if(image.width == 0 || image.height == 0 || image.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
           image.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || image.subresources.empty() ||
           image.firstMip >= 32 ||
           image.firstMip + image.subresources.size() > Texture::CalculateMipLevels(image.width, image.height))
        {
            return false;
        }

        if(image.interpretation != ProjectTextureInterpretation::SRGBColor &&
           image.interpretation != ProjectTextureInterpretation::LinearData &&
           image.interpretation != ProjectTextureInterpretation::NormalMap &&
           image.interpretation != ProjectTextureInterpretation::Opacity &&
           image.interpretation != ProjectTextureInterpretation::ScalarData &&
           image.interpretation != ProjectTextureInterpretation::PackedData &&
           image.interpretation != ProjectTextureInterpretation::SRGBColorAlpha)
        {
            return false;
        }

        // Opacity is one channel: BC4, or R8 where the size is not a multiple of 4.
        const bool opacity = image.interpretation == ProjectTextureInterpretation::Opacity;

        if(opacity && image.resourceFormat != DXGI_FORMAT_BC4_UNORM && image.resourceFormat != DXGI_FORMAT_R8_UNORM)
        {
            return false;
        }

        // M-13: color slots may sample as sRGB or linear (the texture's sRGB import setting); data slots never sRGB.
        const bool color = image.interpretation == ProjectTextureInterpretation::SRGBColor ||
            image.interpretation == ProjectTextureInterpretation::LinearData ||
            TextureInterpretationUsesAlpha(image.interpretation);
        const auto srvMatches = [&](DXGI_FORMAT linear, DXGI_FORMAT srgbFormat)
        {
            return image.srvFormat == linear || (color && image.srvFormat == srgbFormat);
        };
        size_t bytesPerUnit = 0;
        bool compressed = false;

        switch(image.resourceFormat)
        {
        case DXGI_FORMAT_R8_UNORM:
            bytesPerUnit = 1;

            if(!opacity || image.srvFormat != image.resourceFormat)
            {
                return false;
            }

            break;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
            bytesPerUnit = 4;

            if(!srvMatches(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB))
            {
                return false;
            }

            break;
        case DXGI_FORMAT_R16_UNORM:
            // 16-bit heights (TextureCompression::R16): single-channel data only.
            bytesPerUnit = 2;

            if(image.interpretation != ProjectTextureInterpretation::ScalarData || image.srvFormat != image.resourceFormat)
            {
                return false;
            }

            break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            bytesPerUnit = 16;

            if((image.interpretation != ProjectTextureInterpretation::LinearData &&
                image.interpretation != ProjectTextureInterpretation::ScalarData) ||
               image.srvFormat != image.resourceFormat || image.subresources.size() != 1)
            {
                return false;
            }

            break;
        case DXGI_FORMAT_BC1_UNORM:
            compressed = true;
            bytesPerUnit = 8;

            if(!srvMatches(DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB))
            {
                return false;
            }

            break;
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC7_UNORM:
            compressed = true;
            bytesPerUnit = 16;

            if(!srvMatches(image.resourceFormat, image.resourceFormat == DXGI_FORMAT_BC3_UNORM ?
                DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM_SRGB))
            {
                return false;
            }

            break;
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC5_UNORM:
            compressed = true;
            bytesPerUnit = image.resourceFormat == DXGI_FORMAT_BC4_UNORM ? 8 : 16;

            if(image.srvFormat != image.resourceFormat)
            {
                return false;
            }

            break;
        default:
            return false;
        }

        size_t width = (std::max)(1u, image.width >> image.firstMip);
        size_t height = (std::max)(1u, image.height >> image.firstMip);
        size_t previousEnd = 0;

        for(const auto& mip : image.subresources)
        {
            const size_t columns = compressed ? (width + 3) / 4 : width;
            const size_t rows = compressed ? (height + 3) / 4 : height;
            const size_t rowBytes = columns * bytesPerUnit; // Dimensions bounded above.

            if(mip.rowPitch < rowBytes || mip.rowPitch > (std::numeric_limits<size_t>::max)() / rows ||
               mip.slicePitch < mip.rowPitch * rows || mip.offset < previousEnd ||
               mip.offset > image.pixels.size() || mip.slicePitch > image.pixels.size() - mip.offset)
            {
                return false;
            }

            previousEnd = mip.offset + mip.slicePitch;
            width = (std::max)(size_t(1), width / 2);
            height = (std::max)(size_t(1), height / 2);
        }

        return true;
    }

    void Append(PreparedProjectTexture& image, const void* data, size_t rowPitch, size_t slicePitch)
    {
        if(!data || rowPitch == 0 || slicePitch == 0 || slicePitch > image.pixels.max_size() - image.pixels.size())
        {
            throw std::runtime_error("Invalid or oversized texture subresource.");
        }

        const auto* bytes = static_cast<const unsigned char*>(data);
        image.subresources.push_back({image.pixels.size(), rowPitch, slicePitch});
        image.pixels.insert(image.pixels.end(), bytes, bytes + slicePitch);
    }

    // Masked materials: decodes any supported image to RGBA8 mip 0 and whether its format carries alpha.
    void DecodeOpacitySource(const std::filesystem::path& path, const std::string& extension, std::vector<std::uint8_t>& rgba,
        unsigned int& width, unsigned int& height, bool& hasAlphaChannel)
    {
        if(extension == ".dds" && !ImageLoader::IsUncompressedDDS(path))
        {
            DirectX::ScratchImage decoded;

            if(!DDSLoader::Load(path, decoded) || !decoded.GetImage(0, 0, 0))
            {
                throw std::runtime_error("Cannot decode DDS texture.");
            }

            const DXGI_FORMAT format = decoded.GetMetadata().format;

            if(format != DXGI_FORMAT_BC1_UNORM && format != DXGI_FORMAT_BC1_UNORM_SRGB && format != DXGI_FORMAT_BC4_UNORM &&
               format != DXGI_FORMAT_BC5_UNORM && format != DXGI_FORMAT_BC3_UNORM && format != DXGI_FORMAT_BC3_UNORM_SRGB &&
               format != DXGI_FORMAT_BC7_UNORM && format != DXGI_FORMAT_BC7_UNORM_SRGB)
            {
                throw std::runtime_error("Unsupported DDS format; supported formats are BC1, BC3, BC4, BC5, and BC7.");
            }

            DirectX::ScratchImage expanded;

            if(FAILED(DirectX::Decompress(*decoded.GetImage(0, 0, 0), DXGI_FORMAT_R8G8B8A8_UNORM, expanded)) ||
               !expanded.GetImage(0, 0, 0))
            {
                throw std::runtime_error("Cannot decompress DDS texture for opacity.");
            }

            const DirectX::Image& top = *expanded.GetImage(0, 0, 0);
            width = static_cast<unsigned int>(top.width);
            height = static_cast<unsigned int>(top.height);
            rgba.resize(static_cast<size_t>(width) * height * 4);

            for(unsigned int row = 0; row < height; ++row)
            {
                std::memcpy(rgba.data() + static_cast<size_t>(row) * width * 4, top.pixels + row * top.rowPitch,
                    static_cast<size_t>(width) * 4);
            }

            // BC1/BC3/BC7 carry alpha; it counts as an alpha channel only where some texel uses it.
            hasAlphaChannel = false;

            if(format != DXGI_FORMAT_BC4_UNORM && format != DXGI_FORMAT_BC5_UNORM)
            {
                for(size_t texel = 3; texel < rgba.size(); texel += 4)
                {
                    if(rgba[texel] != 255)
                    {
                        hasAlphaChannel = true;
                        break;
                    }
                }
            }

            return;
        }

        const bool supported = extension == ".png" || extension == ".jpg" || extension == ".jpeg" ||
            extension == ".tga" || extension == ".bmp" || extension == ".psd" || extension == ".gif" ||
            extension == ".pic" || extension == ".pnm" || extension == ".ppm" || extension == ".pgm" || extension == ".dds";

        if(!supported)
        {
            throw std::runtime_error("Unsupported opacity texture extension: " + extension);
        }

        ImageInfo info;

        if(!ImageLoader::Info(path, info))
        {
            throw std::runtime_error("Cannot inspect texture.");
        }

        ImageData decoded;

        if(!ImageLoader::Load(path, decoded) || decoded.width == 0 || decoded.height == 0 ||
           decoded.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || decoded.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
           decoded.pixels.size() != static_cast<size_t>(decoded.width) * decoded.height * 4)
        {
            throw std::runtime_error("Cannot decode texture.");
        }

        width = decoded.width;
        height = decoded.height;
        rgba = std::move(decoded.pixels);
        // stb reports 2 (grey + alpha) or 4 (RGBA) for images with an alpha channel.
        hasAlphaChannel = info.channels == 2 || info.channels == 4;
    }

    // Masked materials: the opacity map of any image (OpacityTexturePreparation), BC4 when both sides are multiples of 4
    // (the D3D12 rule for block-compressed top levels), otherwise R8.
    void PrepareOpacity(const std::filesystem::path& path, const std::string& extension, PreparedProjectTexture& image)
    {
        std::vector<std::uint8_t> rgba;
        unsigned int width = 0;
        unsigned int height = 0;
        bool hasAlphaChannel = false;
        DecodeOpacitySource(path, extension, rgba, width, height, hasAlphaChannel);

        const OpacityTexturePreparation::Source source = OpacityTexturePreparation::ChooseSource(rgba, hasAlphaChannel);
        const std::vector<OpacityTexturePreparation::Level> levels =
            OpacityTexturePreparation::BuildMipChain(rgba, width, height, source);

        if(levels.empty())
        {
            throw std::runtime_error("Cannot build the opacity mip chain.");
        }

        image.width = width;
        image.height = height;
        const bool blockCompressed = width % 4 == 0 && height % 4 == 0;

        if(!blockCompressed)
        {
            image.resourceFormat = image.srvFormat = DXGI_FORMAT_R8_UNORM;

            for(const auto& level : levels)
            {
                Append(image, level.values.data(), level.width, level.values.size());
            }

            return;
        }

        // M6: Engine's own integer BC4 encoder, so Debug and Release Editors and the cooker produce the same bytes (the
        // opacity micromap cache keys on mip 0).
        image.resourceFormat = image.srvFormat = DXGI_FORMAT_BC4_UNORM;

        for(const auto& level : levels)
        {
            const std::vector<std::uint8_t> blocks = OpacityTexturePreparation::EncodeBC4(level);
            const size_t rowPitch = static_cast<size_t>((std::max)(1u, (level.width + 3) / 4)) * 8;

            if(blocks.empty())
            {
                throw std::runtime_error("Cannot compress the opacity texture to BC4.");
            }

            Append(image, blocks.data(), rowPitch, blocks.size());
        }
    }

    // ---- M-13 texture import compression (assets/TextureImportSettings.h, Renderer/TextureCompression.h) ----

    void FlipGreen(ImageData& image)
    {
        for(size_t texel = 1; texel < image.pixels.size(); texel += 4)
        {
            image.pixels[texel] = static_cast<unsigned char>(255 - image.pixels[texel]);
        }
    }

    // Max size drops whole top mips (the mip filter already produced them); mipmaps off keeps one level.
    void ApplyLevelSettings(ImageMipChain& mips, const TextureImport::Effective& settings)
    {
        while(settings.maxSize && mips.levels.size() > 1 &&
              (std::max)(mips.levels.front().width, mips.levels.front().height) > settings.maxSize)
        {
            mips.levels.erase(mips.levels.begin());
        }

        if(!settings.mipmaps && mips.levels.size() > 1)
        {
            mips.levels.resize(1);
        }
    }

    unsigned int FirstMip(const TextureMipRange& range, unsigned int width, unsigned int height, unsigned int mips,
        DXGI_FORMAT format)
    {
        unsigned int first = range.fromResidencyFloor ? TextureResidencyFloor(width, height, mips, format) : range.firstMip;

        if(range.minimumTopExtent != 0 && !range.fromResidencyFloor)
        {
            first = 0;

            while(first + 1 < mips && (std::max)(width >> (first + 1), height >> (first + 1)) >= range.minimumTopExtent)
            {
                ++first;
            }

            // A block-compressed texture's top level must be whole blocks.
            while(first > 0 && DirectX::IsCompressed(format) && (((width >> first) % 4) != 0 || ((height >> first) % 4) != 0))
            {
                --first;
            }
        }

        if(first >= mips)
        {
            throw std::runtime_error("The texture has no level at the requested first mip.");
        }

        return first;
    }

    // Streaming phase 1 (p1-04): the levels of `range` of a 2D DDS whose levels are stored as the GPU takes them (block
    // compressed, or R16), reading only the header and those levels. A DDS stores a texture's levels finest first without
    // padding, so they are the file's tail. False (nothing read into image) for any other file, or one whose size is not
    // exactly its header and levels: the caller then loads it whole. Sets the size, firstMip, subresources and pixels; the
    // file's format goes to fileFormat.
    bool ReadDDSRange(const std::filesystem::path& file, const TextureMipRange& range, PreparedProjectTexture& image,
        DXGI_FORMAT& fileFormat, TextureReadReport* report)
    {
        // p1-06: an unreadable file throws, which its callers take as "load it whole" or as a damaged cache entry.
        const StreamingIO::File input(file);
        const std::uint64_t fileBytes = input.Size();
        std::array<std::uint8_t, 148> header{};

        if(fileBytes < header.size())
        {
            return false;
        }

        StreamingIO::Read(input, 0, std::as_writable_bytes(std::span(header)));

        DirectX::TexMetadata metadata{};

        if(FAILED(DirectX::GetMetadataFromDDSMemory(header.data(), header.size(), DirectX::DDS_FLAGS_NONE, metadata)) ||
            metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || metadata.arraySize != 1 || metadata.depth != 1 ||
            metadata.mipLevels == 0 || metadata.width == 0 || metadata.height == 0 ||
            metadata.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || metadata.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            metadata.mipLevels > Texture::CalculateMipLevels(static_cast<unsigned int>(metadata.width),
                static_cast<unsigned int>(metadata.height)) ||
            (!DirectX::IsCompressed(metadata.format) && metadata.format != DXGI_FORMAT_R16_UNORM))
        {
            return false;
        }

        // The four-character code after the pixel format's size and flags: "DX10" adds the extended header.
        const bool extended = std::memcmp(header.data() + 84, "DX10", 4) == 0;
        const std::uint64_t dataStart = extended ? 148 : 128;
        const unsigned int levels = static_cast<unsigned int>(metadata.mipLevels);
        const unsigned int width = static_cast<unsigned int>(metadata.width);
        const unsigned int height = static_cast<unsigned int>(metadata.height);
        const unsigned int first = FirstMip(range, width, height, levels, metadata.format);
        std::vector<PreparedProjectTexture::Subresource> subresources;
        std::uint64_t skipped = 0;
        std::uint64_t kept = 0;

        for(unsigned int mip = 0; mip < levels; ++mip)
        {
            size_t rowPitch = 0;
            size_t slicePitch = 0;

            if(FAILED(DirectX::ComputePitch(metadata.format, (std::max)(1u, width >> mip), (std::max)(1u, height >> mip),
                rowPitch, slicePitch)))
            {
                return false;
            }

            if(mip < first)
            {
                skipped += slicePitch;
                continue;
            }

            subresources.push_back({static_cast<size_t>(kept), rowPitch, slicePitch});
            kept += slicePitch;
        }

        if(dataStart + skipped + kept != fileBytes)
        {
            return false;
        }

        std::vector<unsigned char> pixels(static_cast<size_t>(kept));
        StreamingIO::Read(input, dataStart + skipped, std::as_writable_bytes(std::span(pixels)));

        image.width = width;
        image.height = height;
        image.firstMip = first;
        image.subresources = std::move(subresources);
        image.pixels = std::move(pixels);
        fileFormat = metadata.format;

        if(report)
        {
            report->bytesRead += header.size() + kept;
            report->wholeBytes += fileBytes;
        }

        return true;
    }

    void ReportWholeRead(const std::filesystem::path& file, TextureReadReport* report)
    {
        std::error_code error;
        const std::uintmax_t bytes = report ? std::filesystem::file_size(file, error) : 0;

        if(report && !error)
        {
            report->bytesRead += bytes;
            report->wholeBytes += bytes;
        }
    }

    bool ReadCachedTexture(const std::filesystem::path& file, DXGI_FORMAT resourceFormat, DXGI_FORMAT srvFormat,
        ProjectTextureInterpretation interpretation, const TextureMipRange& range, PreparedProjectTexture& image,
        TextureReadReport* report)
    {
        std::error_code missing;

        if(!std::filesystem::is_regular_file(file, missing))
        {
            return false;
        }

        try
        {
            PreparedProjectTexture ranged;
            DXGI_FORMAT stored = DXGI_FORMAT_UNKNOWN;

            if(!range.Whole() && ReadDDSRange(file, range, ranged, stored, report) && stored == resourceFormat)
            {
                ranged.interpretation = interpretation;
                ranged.resourceFormat = resourceFormat;
                ranged.srvFormat = srvFormat;

                if(Validate(ranged))
                {
                    image = std::move(ranged);
                    return true;
                }
            }

            DirectX::ScratchImage decoded;

            if(!DDSLoader::Load(file, decoded))
            {
                return false;
            }

            const auto& metadata = decoded.GetMetadata();

            if(metadata.format != resourceFormat || metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D ||
               metadata.arraySize != 1 || metadata.depth != 1 || metadata.mipLevels == 0 ||
               metadata.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || metadata.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
            {
                return false;
            }

            PreparedProjectTexture cached;
            cached.interpretation = interpretation;
            cached.width = static_cast<unsigned int>(metadata.width);
            cached.height = static_cast<unsigned int>(metadata.height);
            cached.resourceFormat = resourceFormat;
            cached.srvFormat = srvFormat;

            for(size_t mip = 0; mip < metadata.mipLevels; ++mip)
            {
                const auto* level = decoded.GetImage(mip, 0, 0);

                if(!level)
                {
                    return false;
                }

                Append(cached, level->pixels, level->rowPitch, level->slicePitch);
            }

            if(!Validate(cached))
            {
                return false;
            }

            ReportWholeRead(file, report);
            image = std::move(cached);
            return true;
        }
        catch(const std::exception&)
        {
            return false; // A damaged cache entry is re-encoded.
        }
    }

    // Best effort: a failed write only costs a re-encode next time.
    void WriteCachedTexture(const std::filesystem::path& file, const PreparedProjectTexture& image)
    {
        try
        {
            std::error_code ignored;
            std::filesystem::create_directories(file.parent_path(), ignored);
            DirectX::ScratchImage scratch;

            if(FAILED(scratch.Initialize2D(image.resourceFormat, image.width, image.height, 1, image.subresources.size())))
            {
                return;
            }

            for(size_t mip = 0; mip < image.subresources.size(); ++mip)
            {
                const auto* level = scratch.GetImage(mip, 0, 0);
                const auto& source = image.subresources[mip];

                if(!level || level->slicePitch != source.slicePitch || level->rowPitch != source.rowPitch)
                {
                    return;
                }

                std::memcpy(level->pixels, image.pixels.data() + source.offset, source.slicePitch);
            }

            auto temporary = file;
            temporary += L".tmp" + std::to_wstring(GetCurrentThreadId());

            if(FAILED(DirectX::SaveToDDSFile(scratch.GetImages(), scratch.GetImageCount(), scratch.GetMetadata(),
                DirectX::DDS_FLAGS_NONE, temporary.c_str())))
            {
                std::filesystem::remove(temporary, ignored);
                return;
            }

            if(!MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                std::filesystem::remove(temporary, ignored);
            }
        }
        catch(const std::exception&)
        {
        }
    }

    // 16-bit heights (TextureCompression::R16): the source's grey channel at 16 bits, box-filtered mips (each level's
    // texel averages the up to 2 x 2 texels it covers, D3D sizes), maximum size and mipmaps applied like the other formats.
    void PrepareGray16Texture(const std::filesystem::path& path, const TextureImport::Effective& settings,
        ProjectTextureInterpretation interpretation, PreparedProjectTexture& image)
    {
        Gray16ImageData decoded;

        if(!ImageLoader::LoadGray16(path, decoded) || decoded.width == 0 || decoded.height == 0 ||
           decoded.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || decoded.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        {
            throw std::runtime_error("Cannot decode the texture at 16 bits.");
        }

        std::vector<Gray16ImageData> levels;
        levels.push_back(std::move(decoded));

        while(settings.mipmaps && (levels.back().width > 1 || levels.back().height > 1))
        {
            const Gray16ImageData& source = levels.back();
            Gray16ImageData next;
            next.width = (std::max)(1u, source.width / 2);
            next.height = (std::max)(1u, source.height / 2);
            next.pixels.resize(static_cast<size_t>(next.width) * next.height);

            for(unsigned int y = 0; y < next.height; ++y)
            {
                for(unsigned int x = 0; x < next.width; ++x)
                {
                    std::uint32_t sum = 0;
                    std::uint32_t count = 0;

                    for(unsigned int dy = 0; dy < 2; ++dy)
                    {
                        for(unsigned int dx = 0; dx < 2; ++dx)
                        {
                            const unsigned int sourceX = (std::min)(x * 2 + dx, source.width - 1);
                            const unsigned int sourceY = (std::min)(y * 2 + dy, source.height - 1);
                            sum += source.pixels[static_cast<size_t>(sourceY) * source.width + sourceX];
                            ++count;
                        }
                    }

                    next.pixels[static_cast<size_t>(y) * next.width + x] = static_cast<std::uint16_t>((sum + count / 2) / count);
                }
            }

            levels.push_back(std::move(next));
        }

        while(settings.maxSize && levels.size() > 1 && (std::max)(levels.front().width, levels.front().height) > settings.maxSize)
        {
            levels.erase(levels.begin());
        }

        image.interpretation = interpretation;
        image.width = levels.front().width;
        image.height = levels.front().height;
        image.resourceFormat = DXGI_FORMAT_R16_UNORM;
        image.srvFormat = DXGI_FORMAT_R16_UNORM;

        for(const Gray16ImageData& level : levels)
        {
            Append(image, reinterpret_cast<const unsigned char*>(level.pixels.data()), static_cast<size_t>(level.width) * 2,
                level.pixels.size() * 2);
        }
    }

    // PNG/JPG/... with M-13 settings. Without an import context (or for a source that has no settings) this is the
    // pre-M-13 path: RGBA8 with a full mip chain.
    void PrepareDecodedTexture(const std::filesystem::path& path, ProjectTextureInterpretation interpretation,
        MipFilterMode filter, const ProjectTextureImportContext* import, PreparedProjectTexture& image)
    {
        const bool withSettings = import && !import->projectRoot.empty() && TextureImport::IsCompressibleSource(path);
        TextureImport::Effective settings;
        settings.srgb = TextureInterpretationIsSRGB(interpretation);
        std::filesystem::path cacheFile;

        if(withSettings)
        {
            TextureImportSettings stored;
            std::string error;

            if(!TextureImport::Load(path, stored, &error))
            {
                std::cout << "[TextureImport] " << error << "; using defaults." << std::endl;
            }

            settings = TextureImport::Resolve(stored, interpretation);

            // T3: the first use in a material slot decides the compression and records it, so later uses in other
            // slots and the Inspector show the same choice.
            if(!stored.compressionAssigned && import->persistAutoAssignment)
            {
                TextureImportSettings assigned = stored;
                assigned.compression = settings.compression;
                assigned.compressionAssigned = true;

                if(TextureImport::SaveIfAbsent(path, assigned))
                {
                    std::cout << "[TextureImport] " << path.filename().string() << ": first use assigns "
                              << TextureImport::Name(settings.compression) << "." << std::endl;
                }
            }

            if(settings.compression != TextureCompression::Uncompressed)
            {
                std::string digest = import->sourceDigest;

                if(digest.empty())
                {
                    MaterialThumbnailValidation hasher;
                    digest = hasher.Digest(path);
                }

                if(!digest.empty())
                {
                    cacheFile = TextureImport::CacheFile(import->projectRoot, digest, settings, interpretation, import->effort);

                    if(ReadCachedTexture(cacheFile, TextureCompressionEncoder::ResourceFormat(settings.compression),
                        TextureCompressionEncoder::ShaderFormat(settings.compression, settings.srgb), interpretation,
                        import->range, image, import->report))
                    {
                        return;
                    }
                }
            }
        }

        if(settings.compression == TextureCompression::R16)
        {
            ReportWholeRead(path, import ? import->report : nullptr);
            PrepareGray16Texture(path, settings, interpretation, image);

            if(!cacheFile.empty())
            {
                WriteCachedTexture(cacheFile, image);
            }

            return;
        }

        ReportWholeRead(path, import ? import->report : nullptr);
        ImageData decoded;
        ImageMipChain mips;

        if(!ImageLoader::Load(path, decoded) || decoded.width == 0 || decoded.height == 0 ||
           decoded.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || decoded.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        {
            throw std::runtime_error("Cannot decode texture.");
        }

        if(settings.flipGreen)
        {
            FlipGreen(decoded);
        }

        if(!ImageLoader::GenerateMipChain(decoded, filter, mips) || mips.levels.empty())
        {
            throw std::runtime_error("Cannot generate the texture's mip chain.");
        }

        decoded.pixels = {};
        ApplyLevelSettings(mips, settings);
        image.width = mips.levels.front().width;
        image.height = mips.levels.front().height;

        if(settings.compression != TextureCompression::Uncompressed)
        {
            std::string error;

            if(!TextureCompressionEncoder::CanCompress(image.width, image.height))
            {
                std::cout << "[TextureImport] " << path.filename().string() << ": " << image.width << "x" << image.height
                          << " is not a multiple of 4; loading uncompressed." << std::endl;
            }
            else if(TextureCompressionEncoder::Compress(mips, settings.compression, settings.srgb,
                import->effort, interpretation, image, error))
            {
                if(!cacheFile.empty())
                {
                    WriteCachedTexture(cacheFile, image);
                }

                return;
            }
            else
            {
                std::cout << "[TextureImport] " << path.filename().string() << ": " << error
                          << "; loading uncompressed." << std::endl;
            }
        }

        image.resourceFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        image.srvFormat = settings.srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;

        for(const auto& level : mips.levels)
        {
            Append(image, level.pixels.data(), static_cast<size_t>(level.width) * 4, level.pixels.size());
        }
    }

    bool PrepareProjectTextureWith(const std::filesystem::path& path, ProjectTextureInterpretation interpretation,
        const ProjectTextureImportContext* import, PreparedProjectTexture& prepared, std::string* errorMessage);
}

bool PrepareProjectTexture(const std::filesystem::path& path, ProjectTextureInterpretation interpretation,
    PreparedProjectTexture& prepared, std::string* errorMessage)
{
    return PrepareProjectTextureWith(path, interpretation, nullptr, prepared, errorMessage);
}

bool PrepareProjectTexture(const std::filesystem::path& path, ProjectTextureInterpretation interpretation,
    const ProjectTextureImportContext& import, PreparedProjectTexture& prepared, std::string* errorMessage)
{
    return PrepareProjectTextureWith(path, interpretation, &import, prepared, errorMessage);
}

namespace
{
bool PrepareProjectTextureWith(const std::filesystem::path& path, ProjectTextureInterpretation interpretation,
    const ProjectTextureImportContext* import, PreparedProjectTexture& prepared, std::string* errorMessage)
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    try
    {
        MipFilterMode filter;

        switch(interpretation)
        {
        case ProjectTextureInterpretation::SRGBColor: filter = MipFilterMode::SRGBColor; break;
        case ProjectTextureInterpretation::LinearData: filter = MipFilterMode::LinearData; break;
        case ProjectTextureInterpretation::NormalMap: filter = MipFilterMode::NormalMap; break;
        case ProjectTextureInterpretation::Opacity: filter = MipFilterMode::LinearData; break;
        case ProjectTextureInterpretation::ScalarData: filter = MipFilterMode::LinearData; break;
        case ProjectTextureInterpretation::PackedData: filter = MipFilterMode::LinearData; break;
        case ProjectTextureInterpretation::SRGBColorAlpha: filter = MipFilterMode::SRGBColor; break;
        default: throw std::runtime_error("Unsupported project texture sampling interpretation.");
        }

        PreparedProjectTexture image;
        image.interpretation = interpretation;
        std::string extension = path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char character)
        {
            return static_cast<char>(std::tolower(character));
        });
        const bool srgb = TextureInterpretationIsSRGB(interpretation);
        const TextureMipRange range = import ? import->range : TextureMipRange{};
        TextureReadReport* const report = import ? import->report : nullptr;

        if(interpretation == ProjectTextureInterpretation::Opacity)
        {
            ReportWholeRead(path, report);
            PrepareOpacity(path, extension, image);
        }
        else if(extension == ".dds" && !ImageLoader::IsUncompressedDDS(path))
        {
            DirectX::ScratchImage decoded;
            DXGI_FORMAT fileFormat = DXGI_FORMAT_UNKNOWN;
            const bool ranged = !range.Whole() && ReadDDSRange(path, range, image, fileFormat, report);

            if(!ranged)
            {
                ReportWholeRead(path, report);

                if(!DDSLoader::Load(path, decoded))
                {
                    throw std::runtime_error("Cannot decode DDS texture.");
                }

                fileFormat = decoded.GetMetadata().format;
            }

            switch(fileFormat)
            {
            case DXGI_FORMAT_BC1_UNORM:
            case DXGI_FORMAT_BC1_UNORM_SRGB:
                image.resourceFormat = DXGI_FORMAT_BC1_UNORM;
                image.srvFormat = srgb ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;
                break;
            case DXGI_FORMAT_BC3_UNORM:
            case DXGI_FORMAT_BC3_UNORM_SRGB:
                image.resourceFormat = DXGI_FORMAT_BC3_UNORM;
                image.srvFormat = srgb ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM;
                break;
            case DXGI_FORMAT_BC7_UNORM:
            case DXGI_FORMAT_BC7_UNORM_SRGB:
                image.resourceFormat = DXGI_FORMAT_BC7_UNORM;
                image.srvFormat = srgb ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;
                break;
            case DXGI_FORMAT_BC4_UNORM:
            case DXGI_FORMAT_BC5_UNORM:

                if(srgb)
                {
                    throw std::runtime_error("BC4/BC5 textures cannot use sRGB sampling.");
                }

                image.resourceFormat = image.srvFormat = fileFormat;
                break;
            default:
                throw std::runtime_error("Unsupported DDS format; supported formats are BC1, BC3, BC4, BC5, and BC7.");
            }

            if(!ranged)
            {
                const auto& metadata = decoded.GetMetadata();

                if(metadata.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
                   metadata.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
                   metadata.mipLevels > Texture::CalculateMipLevels(static_cast<unsigned int>(metadata.width),
                       static_cast<unsigned int>(metadata.height)))
                {
                    throw std::runtime_error("Invalid DDS dimensions or mip count.");
                }

                image.width = static_cast<unsigned int>(metadata.width);
                image.height = static_cast<unsigned int>(metadata.height);

                for(size_t mip = 0; mip < metadata.mipLevels; ++mip)
                {
                    const auto* level = decoded.GetImage(mip, 0, 0);

                    if(!level)
                    {
                        throw std::runtime_error("Invalid DDS mip data.");
                    }

                    Append(image, level->pixels, level->rowPitch, level->slicePitch);
                }
            }
        }
        else if(extension == ".hdr")
        {
            if(interpretation != ProjectTextureInterpretation::LinearData &&
               interpretation != ProjectTextureInterpretation::ScalarData)
            {
                throw std::runtime_error("HDR textures require linear interpretation; sRGB and normal-map HDR loading are unsupported.");
            }

            ReportWholeRead(path, report);
            HDRImageData decoded;

            if(!ImageLoader::LoadHDR(path, decoded) || decoded.width == 0 || decoded.height == 0 ||
               decoded.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || decoded.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
               decoded.pixels.size() != static_cast<size_t>(decoded.width) * decoded.height * 4)
            {
                throw std::runtime_error("Cannot decode HDR texture or invalid pixel layout.");
            }

            image.width = decoded.width;
            image.height = decoded.height;
            image.resourceFormat = image.srvFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
            Append(image, decoded.pixels.data(), static_cast<size_t>(decoded.width) * 16, decoded.pixels.size() * sizeof(float));
        }
        else
        {
            const bool supported = extension == ".png" || extension == ".jpg" || extension == ".jpeg" ||
                extension == ".tga" || extension == ".bmp" || extension == ".psd" || extension == ".gif" ||
                extension == ".pic" || extension == ".pnm" || extension == ".ppm" || extension == ".pgm" ||
                extension == ".dds"; // uncompressed DDS: decoded, then mipped/compressed like PNG

            if(!supported)
            {
                throw std::runtime_error("Unsupported project texture extension: " + extension);
            }

            PrepareDecodedTexture(path, interpretation, filter, import, image);
        }

        if(!Validate(image))
        {
            throw std::runtime_error("Invalid prepared texture dimensions, format, or subresource layout.");
        }

        if(image.firstMip == 0 && !range.Whole() && !range.fromResidencyFloor)
        {
            KeepTextureMipRange(image, range);
        }

        prepared = std::move(image);
        return true;
    }
    catch(const std::exception& error)
    {
        if(errorMessage)
        {
            *errorMessage = "Texture preparation failed for " + path.string() + ": " + error.what();
        }

        return false;
    }
}
}

bool UploadPreparedProjectTexture(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& heap,
    const PreparedProjectTexture& prepared, Texture& texture, std::string* errorMessage)
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(!device || texture.GetResource() || prepared.firstMip != 0 || !Validate(prepared))
    {
        if(errorMessage)
        {
            *errorMessage = "Texture upload requires an empty destination and valid prepared data.";
        }

        return false;
    }

    try
    {
        std::vector<TextureSubresourceData> subresources;
        subresources.reserve(prepared.subresources.size());

        for(const auto& mip : prepared.subresources)
        {
            subresources.push_back({prepared.pixels.data() + mip.offset, mip.rowPitch, mip.slicePitch});
        }

        // Phase C: project textures are placed whatever their size (streaming frees them during the session).
        const TextureMemoryAllocator::StreamedTexturePlacementScope placement;

        if(!texture.InitializeMipmapped(device, prepared.width, prepared.height,
            static_cast<unsigned int>(subresources.size()), prepared.resourceFormat) ||
           !uploader.UploadTexture(texture.GetResource(), subresources.data(), static_cast<unsigned int>(subresources.size())) ||
           !texture.CreateSRV(device, heap, prepared.srvFormat))
        {
            texture.Shutdown();

            if(errorMessage)
            {
                *errorMessage = "Failed to create/upload prepared texture or allocate its SRV.";
            }

            return false;
        }

        return true;
    }
    catch(const std::exception& error)
    {
        // Post-submission uncertainty terminates inside ResourceUploader, never reaches cleanup.
        texture.Shutdown();

        if(errorMessage)
        {
            *errorMessage = std::string("Prepared texture upload failed: ") + error.what();
        }

        return false;
    }
}

bool LoadProjectTexture(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& heap,
    const std::filesystem::path& path, ProjectTextureInterpretation interpretation,
    Texture& texture, std::string* errorMessage, const ProjectTextureImportContext* import)
{
    PreparedProjectTexture prepared;
    return SceneSwitchTiming::MeasureCall(SceneSwitchTiming::Stage::TexturePreparation, [&]()
    {
        return PrepareProjectTextureWith(path, interpretation, import, prepared, errorMessage);
    }) && SceneSwitchTiming::MeasureCall(SceneSwitchTiming::Stage::TextureUpload, [&]()
    {
        return UploadPreparedProjectTexture(device, uploader, heap, prepared, texture, errorMessage);
    });
}

bool ValidatePreparedProjectTexture(const PreparedProjectTexture& prepared)
{
    return Validate(prepared);
}

unsigned int TextureResidencyFloor(unsigned int width, unsigned int height, unsigned int mips, DXGI_FORMAT format)
{
    constexpr unsigned int FloorTexels = 256;
    const bool blocks = DirectX::IsCompressed(format);
    unsigned int floor = 0;

    while(floor + 1 < mips)
    {
        const unsigned int nextWidth = (std::max)(1u, width >> (floor + 1));
        const unsigned int nextHeight = (std::max)(1u, height >> (floor + 1));

        if((std::max)(nextWidth, nextHeight) < FloorTexels || (blocks && (nextWidth % 4 != 0 || nextHeight % 4 != 0)))
        {
            break;
        }

        ++floor;
    }

    return floor;
}

void KeepTextureMipRange(PreparedProjectTexture& image, const TextureMipRange& range)
{
    const unsigned int levels = image.firstMip + static_cast<unsigned int>(image.subresources.size());
    const unsigned int first = FirstMip(range, image.width, image.height, levels, image.resourceFormat);

    if(first < image.firstMip)
    {
        throw std::runtime_error("The prepared texture does not hold the requested first mip.");
    }

    if(first == image.firstMip)
    {
        return;
    }

    const unsigned int dropped = first - image.firstMip;
    const size_t start = image.subresources[dropped].offset;
    // A new vector: the dropped levels' memory goes back.
    image.pixels = std::vector<unsigned char>(image.pixels.begin() + static_cast<std::ptrdiff_t>(start), image.pixels.end());
    image.subresources.erase(image.subresources.begin(), image.subresources.begin() + dropped);

    for(auto& level : image.subresources)
    {
        level.offset -= start;
    }

    image.firstMip = first;
}

PreparedTextureUpload::PreparedTextureUpload(const PreparedProjectTexture& prepared)
    : m_prepared(std::make_shared<const PreparedProjectTexture>(prepared))
{
}

PreparedTextureUpload::PreparedTextureUpload(GpuMipCopy copy)
    : m_gpuCopy(std::move(copy))
{
}

PreparedTextureUpload::RecordResult PreparedTextureUpload::RecordGpuMipCopy(ID3D12Device* device, DescriptorHeap& heap,
    ID3D12GraphicsCommandList* commands, std::uint64_t generation, unsigned int slot, std::string& error)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);
    error.clear();
    ID3D12Resource* source = m_gpuCopy.source ? m_gpuCopy.source->GetResource() : nullptr;

    if(m_state != State::Queued || m_cancelled || !device || !commands || generation == 0 || !source ||
        m_gpuCopy.mips == 0 || m_gpuCopy.width == 0 || m_gpuCopy.height == 0 ||
        m_gpuCopy.firstMip + m_gpuCopy.mips != source->GetDesc().MipLevels)
    {
        error = "Invalid GPU mip copy or recording context.";

        if(m_state == State::Queued)
        {
            m_state = State::Rejected;
        }

        return RecordResult::Rejected;
    }

    if(heap.GetAvailableCount() == 0)
    {
        error = "Deferred: texture descriptor capacity unavailable.";
        return RecordResult::Deferred;
    }

    try
    {
        // Streamed textures are placed whatever their size (phase C).
        const TextureMemoryAllocator::StreamedTexturePlacementScope placement;

        if(!m_texture.InitializeMipmapped(device, m_gpuCopy.width, m_gpuCopy.height, m_gpuCopy.mips,
            m_gpuCopy.resourceFormat) || !m_texture.CreateSRV(device, heap, m_gpuCopy.srvFormat))
        {
            throw std::runtime_error("Cannot allocate the mip-streamed texture or its SRV.");
        }

        m_dependency = m_texture.Retain();

        if(!m_dependency)
        {
            throw std::runtime_error("Cannot retain the mip-streamed texture allocation.");
        }

        const D3D12_RESOURCE_DESC description = m_texture.GetResource()->GetDesc();
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&description, 0, m_gpuCopy.mips, 0, nullptr, nullptr, nullptr, &bytes);
        m_gpuCopyBytes = static_cast<size_t>(bytes);
        m_uploadBytes = 0;
        m_stagingBytes = 0;
        m_generation = generation;
        m_slot = slot;
        m_copyPhase = CopyPhase::None;
        m_state = State::Recorded; // All fallible preparation finished before the first command.

        TextureMemoryAllocator::RecordActivation(commands, m_texture.GetResource(), D3D12_RESOURCE_STATE_COPY_DEST);
        std::vector<D3D12_RESOURCE_BARRIER> barriers;
        barriers.reserve(m_gpuCopy.mips);

        const auto sourceBarriers = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            barriers.clear();

            for(unsigned int level = 0; level < m_gpuCopy.mips && before != after; ++level)
            {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = source;
                barrier.Transition.Subresource = m_gpuCopy.firstMip + level;
                barrier.Transition.StateBefore = before;
                barrier.Transition.StateAfter = after;
                barriers.push_back(barrier);
            }

            if(!barriers.empty())
            {
                commands->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
            }
        };

        sourceBarriers(m_gpuCopy.sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);

        for(unsigned int level = 0; level < m_gpuCopy.mips; ++level)
        {
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = source;
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            from.SubresourceIndex = m_gpuCopy.firstMip + level;
            D3D12_TEXTURE_COPY_LOCATION to{};
            to.pResource = m_texture.GetResource();
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.SubresourceIndex = level;
            commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }

        sourceBarriers(D3D12_RESOURCE_STATE_COPY_SOURCE, m_gpuCopy.sourceState);
        m_texture.Transition(commands, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        return RecordResult::Recorded;
    }
    catch(const std::exception& exception)
    {
        if(m_state == State::Recorded)
        {
            m_state = State::Uncertain;
            error = "Recording failed after commands may have been emitted; retaining upload allocations.";
            return RecordResult::Rejected;
        }

        m_texture.Shutdown();
        m_dependency.reset();
        m_state = State::Rejected;
        error = exception.what();
        return RecordResult::Rejected;
    }
}

PreparedTextureUpload::PreparedTextureUpload(std::shared_ptr<const PreparedProjectTexture> prepared, unsigned int firstMip)
    : m_prepared(std::move(prepared)), m_firstMip(firstMip)
{
}

PreparedTextureUpload::~PreparedTextureUpload()
{
    if(m_state == State::Recorded || m_state == State::Submitted || m_state == State::Uncertain)
    {
        std::terminate(); // Potential GPU use cannot be resolved by destruction.
    }

    m_texture.Shutdown();
}

PreparedTextureUpload::RecordResult PreparedTextureUpload::Record(ID3D12Device* device, DescriptorHeap& heap,
    ID3D12GraphicsCommandList* commands, std::uint64_t generation, unsigned int slot,
    size_t availableStaging, std::string& error, ID3D12GraphicsCommandList* copyCommands, CopyUploadRing* ring)
{
    if(IsGpuMipCopy())
    {
        return RecordGpuMipCopy(device, heap, commands, generation, slot, error);
    }

    const bool copyQueue = copyCommands && ring;

    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    error.clear();

    if(m_state != State::Queued || m_cancelled || !device || !commands || generation == 0 || !m_prepared || !Validate(*m_prepared))
    {
        error = "Invalid prepared texture upload or recording context.";

        if(m_state == State::Queued)
        {
            m_state = State::Rejected;
        }

        return RecordResult::Rejected;
    }

    try
    {
        // Phase E: a mip-streaming grow uploads the chain from m_firstMip (that level becomes the texture's top).
        const auto allLevels = m_prepared->firstMip + static_cast<unsigned int>(m_prepared->subresources.size());

        if(m_firstMip >= allLevels || m_firstMip < m_prepared->firstMip)
        {
            throw std::runtime_error("Prepared texture has no level at the requested first mip.");
        }

        const unsigned int firstPrepared = m_firstMip - m_prepared->firstMip;

        const auto count = allLevels - m_firstMip;
        const unsigned int topWidth = (std::max)(1u, m_prepared->width >> m_firstMip);
        const unsigned int topHeight = (std::max)(1u, m_prepared->height >> m_firstMip);
        if(heap.GetAvailableCount() == 0)
        {
            error = "Deferred: texture descriptor capacity unavailable.";
            return RecordResult::Deferred;
        }
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        description.Width = topWidth;
        description.Height = topHeight;
        description.DepthOrArraySize = 1;

        description.MipLevels = static_cast<UINT16>(count);
        description.Format = m_prepared->resourceFormat;
        description.SampleDesc.Count = 1;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
        std::vector<UINT> rows(count);
        std::vector<UINT64> rowBytes(count);
        UINT64 size = 0;
        device->GetCopyableFootprints(&description, 0, count, 0, footprints.data(), rows.data(), rowBytes.data(), &size);

        if(size == 0 || size > (std::numeric_limits<size_t>::max)())
        {
            throw std::runtime_error("Invalid upload footprint size.");
        }

        if(size > 64ull * 1024 * 1024)
        {
            throw std::runtime_error("Prepared texture exceeds the 64 MiB staging limit.");
        }

        if(size > availableStaging)
        {
            error = "Deferred: prepared texture staging capacity unavailable.";
            return RecordResult::Deferred;
        }

        for(unsigned int index = 0; index < count; ++index)
        {
            const auto& mip = m_prepared->subresources[firstPrepared + index];

            if(rows[index] == 0 || rowBytes[index] == 0 || rowBytes[index] > mip.rowPitch ||
               static_cast<UINT64>(rows[index] - 1) * mip.rowPitch + rowBytes[index] > mip.slicePitch ||
               footprints[index].Offset > size ||
               static_cast<UINT64>(rows[index] - 1) * footprints[index].Footprint.RowPitch + rowBytes[index] > size - footprints[index].Offset)
            {
                throw std::runtime_error("Prepared texture does not match D3D12 copy footprints.");
            }
        }

        // Copy queue: staging from the ring (footprints offset by the allocation); otherwise a committed buffer per upload.
        ID3D12Resource* stagingResource = nullptr;
        std::uint64_t stagingBase = 0;
        void* mapped = nullptr;

        if(copyQueue)
        {
            const auto allocation = ring->Allocate(size);

            if(!allocation)
            {
                error = "Deferred: copy upload ring capacity unavailable.";
                return RecordResult::Deferred;
            }

            stagingResource = allocation->resource;
            stagingBase = allocation->offset;
            mapped = allocation->cpu;
        }
        else
        {
            D3D12_HEAP_PROPERTIES properties{};
            properties.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC buffer{};
            buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            buffer.Width = size;
            buffer.Height = 1;
            buffer.DepthOrArraySize = 1;

            buffer.MipLevels = 1;
            buffer.SampleDesc.Count = 1;
            buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            if(FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(m_staging.ReleaseAndGetAddressOf()))))
            {
                throw std::runtime_error("Cannot allocate texture upload staging.");
            }

            MemoryRegistry::TrackResource(m_staging);

            D3D12_RANGE readRange{0, 0};

            if(FAILED(m_staging->Map(0, &readRange, &mapped)))
            {
                throw std::runtime_error("Cannot map texture upload staging.");
            }

            stagingResource = m_staging.Get();
        }

        for(unsigned int index = 0; index < count; ++index)
        {
            const auto& mip = m_prepared->subresources[firstPrepared + index];

            for(UINT row = 0; row < rows[index]; ++row)
            {
                std::memcpy(static_cast<unsigned char*>(mapped) + footprints[index].Offset +
                    static_cast<size_t>(row) * footprints[index].Footprint.RowPitch,
                    m_prepared->pixels.data() + mip.offset + static_cast<size_t>(row) * mip.rowPitch,
                    static_cast<size_t>(rowBytes[index]));
            }
        }

        if(!copyQueue)
        {
            m_staging->Unmap(0, nullptr);
        }

        // Phase C: project textures are placed whatever their size (streaming frees them during the session).
        const TextureMemoryAllocator::StreamedTexturePlacementScope placement;

        if(!m_texture.InitializeMipmapped(device, topWidth, topHeight, count, m_prepared->resourceFormat) ||
           !m_texture.CreateSRV(device, heap, m_prepared->srvFormat))
        {
            throw std::runtime_error("Cannot allocate unpublished texture or its SRV.");
        }

        m_dependency = m_texture.Retain(); // K.4A lease keeps resource and descriptors together.

        if(!m_dependency)
        {
            throw std::runtime_error("Cannot retain unpublished texture allocation.");
        }

        m_stagingBytes = copyQueue ? 0 : static_cast<size_t>(size);
        m_uploadBytes = static_cast<size_t>(size);
        m_generation = generation;
        m_slot = slot;
        m_copyPhase = copyQueue ? CopyPhase::Copying : CopyPhase::None;
        m_state = State::Recorded; // All fallible preparation finished before the first command.

        // A placed texture is activated before the copies that initialize every subresource (TextureMemoryAllocator.h).
        TextureMemoryAllocator::RecordActivation(commands, m_texture.GetResource(), D3D12_RESOURCE_STATE_COPY_DEST);

        if(copyQueue)
        {
            // A copy queue writes only textures in COMMON: the frame list (submitted before the copy list, which waits for it)
            // leaves the activated texture there.
            m_texture.Transition(commands, D3D12_RESOURCE_STATE_COMMON);
        }

        for(unsigned int index = 0; index < count; ++index)
        {
            D3D12_TEXTURE_COPY_LOCATION source{};
            source.pResource = stagingResource;
            source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            source.PlacedFootprint = footprints[index];
            source.PlacedFootprint.Offset += stagingBase;
            D3D12_TEXTURE_COPY_LOCATION destination{};
            destination.pResource = m_texture.GetResource();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            destination.SubresourceIndex = index;
            (copyQueue ? copyCommands : commands)->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        }

        if(copyQueue)
        {
            // The copy queue leaves the texture in COMMON; a frame list transitions it once the copies complete.
            return RecordResult::Recorded;
        }

        m_texture.Transition(commands, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        return RecordResult::Recorded;
    }
    catch(const std::exception& exception)
    {
        if(m_state == State::Recorded)
        {
            m_state = State::Uncertain;
            error = "Recording failed after commands may have been emitted; retaining upload allocations.";
            return RecordResult::Rejected;
        }

        m_texture.Shutdown();
        m_dependency.reset();
        m_staging.Reset();
        m_state = State::Rejected;
        error = exception.what();
        return RecordResult::Rejected;
    }
}

void PreparedTextureUpload::ConfirmSubmission(std::uint64_t generation, std::uint64_t fence, std::uint64_t copyFence)
{
    if(m_state == State::Recorded && m_generation == generation)
    {
        if(fence == 0 || fence == UINT64_MAX || (m_copyPhase == CopyPhase::Copying && copyFence == 0))
        {
            m_state = State::Uncertain;
            return;
        }

        if(m_copyPhase == CopyPhase::Copying)
        {
            m_copyFence = copyFence;
            m_state = State::Submitted;
            m_prepared.reset();
            return;
        }

        // A finished copy-queue upload (or a frame-queue one): Ready after this frame.
        m_copyPhase = CopyPhase::None;

        m_fence = fence;
        m_state = State::Submitted;
        m_prepared.reset(); // GPU now reads staging, not these original CPU bytes.
    }
}

void PreparedTextureUpload::PollCopy(std::uint64_t completedCopyFence)
{
    if(m_state == State::Submitted && m_copyPhase == CopyPhase::Copying && completedCopyFence != UINT64_MAX &&
        completedCopyFence >= m_copyFence)
    {
        m_copyPhase = CopyPhase::Copied;

        if(m_cancelled)
        {
            // Copied and never exposed; the frame that activated it completed before the copies began.
            ClearAfterGPUDrain();
        }
    }
}

void PreparedTextureUpload::RecordCopyFinish(ID3D12GraphicsCommandList* commands, std::uint64_t generation)
{
    if(!NeedsCopyFinish() || !commands || generation == 0)
    {
        return;
    }

    // Resources used on a copy queue decay to COMMON when its work completes.
    m_texture.RestoreStatesAfterAbort(std::vector<D3D12_RESOURCE_STATES>(m_texture.GetSubresourceStates().size(),
        D3D12_RESOURCE_STATE_COMMON));
    m_texture.Transition(commands, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    m_generation = generation;
    m_state = State::Recorded;
}

void PreparedTextureUpload::Discard(std::uint64_t generation)
{
    if(m_state == State::Recorded && m_generation == generation && m_copyPhase == CopyPhase::Copied)
    {
        // The transition never ran: the texture waits for the next frame list (its tracked state returns with the recording).
        m_state = State::Submitted;
        return;
    }

    if(m_state == State::Recorded && m_generation == generation)
    {
        m_copyPhase = CopyPhase::None;
        m_texture.Shutdown();
        m_dependency.reset();
        m_staging.Reset();
        m_stagingBytes = 0;
        m_state = m_cancelled ? State::Cancelled : State::Queued;
    }
}

void PreparedTextureUpload::MarkUncertain(std::uint64_t generation) noexcept
{
    if(m_state == State::Recorded && m_generation == generation)
    {
        m_state = State::Uncertain;
    }
}

void PreparedTextureUpload::Poll(std::uint64_t completedFence)
{
    if(m_state == State::Submitted && m_copyPhase == CopyPhase::None && completedFence != UINT64_MAX && completedFence >= m_fence)
    {
        m_staging.Reset();
        m_stagingBytes = 0;
        m_gpuCopy.source.reset(); // Phase E: the copies from the source are complete.
        m_state = State::Ready;

        if(m_cancelled)
        {
            ClearAfterGPUDrain(); // This upload's exact submission completed; it was never exposed.
        }
    }
}

void PreparedTextureUpload::Cancel() noexcept
{
    m_cancelled = true;

    if(m_state == State::Queued || m_state == State::Ready || m_state == State::Rejected)
    {
        m_state = State::Cancelled;
    }
}

bool PreparedTextureUpload::CanRetire() const noexcept
{
    return m_cancelled && (m_state == State::Cancelled || m_state == State::Rejected);
}

void PreparedTextureUpload::ClearAfterGPUDrain()
{
    m_cancelled = true;
    m_gpuCopy.source.reset();
    m_texture.Shutdown();
    m_dependency.reset();
    m_staging.Reset();
    m_stagingBytes = 0;
    m_prepared.reset();
    m_state = State::Cancelled;
}

bool PreparedTextureUpload::Take(Texture& destination)
{
    if(m_state != State::Ready || destination.GetResource())
    {
        return false;
    }

    destination = std::move(m_texture);
    m_dependency.reset();
    m_cancelled = true;
    m_state = State::Cancelled;
    return true;
}
