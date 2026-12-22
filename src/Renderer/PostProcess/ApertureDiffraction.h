#pragma once

#include <cstdint>
#include <vector>

// Post processing PP1 (build/postfx/Post_Processing_Design.md §5): the sun glare's diffraction star, from the camera's aperture. The
// aperture (a regular polygon of `blades` straight blades, rotated by `rotation` radians) is Fourier transformed into its far-field
// diffraction pattern (Fraunhofer: the point spread function is |FFT(aperture)|^2), then spread over the visible spectrum (the
// pattern scales with the wavelength, giving the faint rainbow edges of real sun stars). The central Airy core (the sun's own image,
// which the sky already draws) is removed. Computed on the CPU when the blades change (about 30 ms for 256^2).
namespace ApertureDiffraction
{
    constexpr std::uint32_t Size = 256;

    // Size x Size texels, RGBA (alpha 1), centre at (Size / 2, Size / 2): the star's share of the light per texel. Each color channel
    // sums to 1 over the texture, so the glare's energy is set by the caller's fraction, independently of the blades.
    std::vector<float> BuildStar(std::uint32_t blades, float rotation);

    // The aperture mask itself (Size x Size, 0-1 coverage), for tests and the bokeh shape.
    std::vector<float> BuildAperture(std::uint32_t blades, float rotation, float circumradius);
}
