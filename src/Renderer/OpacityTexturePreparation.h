#pragma once

#include <cstdint>
#include <vector>

// Masked materials (2026-12-03): the opacity texture a masked material samples (ProjectTextureInterpretation::Opacity).
// One channel, built from any source image: its alpha when the source has an alpha channel, its red channel when the
// source is greyscale, and fully opaque for a colour image without alpha (a masked material whose base colour has no
// alpha stays solid rather than taking red as opacity). A greyscale image whose alpha channel cuts nothing (every alpha
// passes the reference cutoff) but whose red does is a mask saved as RGBA, and takes red too.
//
// Mip 0 is the source exactly, because ray tracing and opacity micromaps test against mip 0. Each smaller mip is the box
// average of the one above, then scaled so the fraction of texels at or above the reference cutoff matches mip 0
// (coverage-preserving mips, Castaño 2010), so fences and leaves keep their density with distance instead of thinning out.
// A level the scale cannot match (thin strands whose averaged texels tie, such as a chain-link fence) is dithered instead
// (alpha distribution, Wyman and Yuksel 2018): exactly mip 0's fraction of its texels pass.
namespace OpacityTexturePreparation
{
    // The cutoff coverage is preserved for. Materials with another cutoff still work, slightly less exactly in the
    // distance (the material default is the same 0.5).
    inline constexpr float ReferenceCutoff = 0.5f;

    enum class Source
    {
        Alpha,
        Red,
        Opaque
    };

    struct Level
    {
        unsigned int width = 0;
        unsigned int height = 0;
        std::vector<std::uint8_t> values;
    };

    // Which channel of an RGBA8 image (4 bytes per texel) holds opacity. hasAlphaChannel: whether the source format had
    // one (an image whose alpha is all 255 still counts, and gives a fully opaque map, unless the image is a greyscale
    // mask: see above).
    Source ChooseSource(const std::vector<std::uint8_t>& rgba, bool hasAlphaChannel);

    // The full mip chain (largest first) of the opacity in rgba, as 8-bit values.
    std::vector<Level> BuildMipChain(const std::vector<std::uint8_t>& rgba, unsigned int width, unsigned int height,
        Source source);

    // The fraction of a level's texels at or above cutoff (0..255 scale).
    double Coverage(const Level& level, float cutoff);
    // BC4_UNORM blocks of one level (8 bytes per 4x4 block, rows of ceil(width/4) blocks; edge blocks repeat the last
    // row/column). Integer-only and single-threaded per block, so every build (Debug, Release, any CPU) gives the same
    // bytes: the opacity micromap cache keys on them, and a cooked game must find the micromaps the Editor baked.
    // Per block: both BC4 modes, endpoints searched around the block's range, fewest flips of the 0.5
    // cutoff decision first, then least squared error (ties: first found).
    std::vector<std::uint8_t> EncodeBC4(const Level& level);
}
