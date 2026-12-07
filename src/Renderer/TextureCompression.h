#pragma once

#include "Renderer/ImageLoader.h"
#include "Renderer/ProjectTextureLoader.h"
#include "assets/TextureImportSettings.h"

#include <string>

// M-13 block compression of a prepared RGBA8 mip chain. BC1, BC4 and BC5 use DirectXTex; BC7 uses bc7e (scalar C++
// port, external/bc7e). Work is split over the shared JobPool with ParallelFor, so it is safe to call from the texture
// preparation worker, a pool job, or the Build Game thread.
namespace TextureCompressionEncoder
{
    // BC formats need the top level's sides to be multiples of 4 (lower mips are padded by the format).
    bool CanCompress(unsigned width, unsigned height);

    DXGI_FORMAT ResourceFormat(TextureCompression compression);
    DXGI_FORMAT ShaderFormat(TextureCompression compression, bool srgb);

    // `mips` holds tightly packed RGBA8 levels (ImageLoader::GenerateMipChain). BC1 and BC7 ignore alpha: Engine samples
    // colour textures as RGB, and masked opacity has its own BC4 map. BC7 keeps the alpha of layer maps, which sample it. On success `prepared` gets the compressed
    // levels, formats and interpretation; on failure it is untouched.
    bool Compress(const ImageMipChain& mips, TextureCompression compression, bool srgb, TextureEncodeEffort effort,
        ProjectTextureInterpretation interpretation, PreparedProjectTexture& prepared, std::string& error);
}
