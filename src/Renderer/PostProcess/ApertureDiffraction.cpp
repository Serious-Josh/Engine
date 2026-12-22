#include "Renderer/PostProcess/ApertureDiffraction.h"

#include <algorithm>
#include <cmath>
#include <complex>

namespace
{
    constexpr float Pi = 3.14159265358979f;

    // In-place iterative radix-2 FFT of `count` (a power of two) values spaced `stride` apart.
    void Fft(std::complex<float>* data, std::uint32_t count, std::uint32_t stride)
    {
        for(std::uint32_t i = 1, j = 0; i < count; ++i)
        {
            std::uint32_t bit = count >> 1;

            for(; j & bit; bit >>= 1)
            {
                j ^= bit;
            }

            j ^= bit;

            if(i < j)
            {
                std::swap(data[i * stride], data[j * stride]);
            }
        }

        for(std::uint32_t length = 2; length <= count; length <<= 1)
        {
            const float angle = -2.0f * Pi / float(length);
            const std::complex<float> step(std::cos(angle), std::sin(angle));

            for(std::uint32_t start = 0; start < count; start += length)
            {
                std::complex<float> twiddle(1.0f, 0.0f);

                for(std::uint32_t k = 0; k < length / 2; ++k)
                {
                    std::complex<float>& even = data[(start + k) * stride];
                    std::complex<float>& odd = data[(start + k + length / 2) * stride];
                    const std::complex<float> product = odd * twiddle;
                    odd = even - product;
                    even += product;
                    twiddle *= step;
                }
            }
        }
    }

    float Smoothstep(float edge0, float edge1, float x)
    {
        const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    // Bilinear sample of a Size x Size image, zero outside.
    float Sample(const std::vector<float>& image, float x, float y)
    {
        constexpr std::uint32_t N = ApertureDiffraction::Size;
        const float fx = std::floor(x);
        const float fy = std::floor(y);
        const int x0 = int(fx);
        const int y0 = int(fy);
        const float tx = x - fx;
        const float ty = y - fy;
        const auto at = [&](int px, int py)
        {
            return px < 0 || py < 0 || px >= int(N) || py >= int(N) ? 0.0f : image[std::size_t(py) * N + std::size_t(px)];
        };
        return (at(x0, y0) * (1.0f - tx) + at(x0 + 1, y0) * tx) * (1.0f - ty) + (at(x0, y0 + 1) * (1.0f - tx) + at(x0 + 1, y0 + 1) * tx) * ty;
    }

    // Approximate camera spectral sensitivities (Gaussians; red with a small violet lobe), for the spectral spread.
    float Sensitivity(int channel, float nanometres)
    {
        const auto gauss = [](float x, float centre, float width) { return std::exp(-0.5f * (x - centre) * (x - centre) / (width * width)); };

        switch(channel)
        {
            case 0: return gauss(nanometres, 600.0f, 35.0f) + 0.1f * gauss(nanometres, 430.0f, 15.0f);
            case 1: return gauss(nanometres, 545.0f, 35.0f);
            default: return gauss(nanometres, 455.0f, 25.0f);
        }
    }
}

std::vector<float> ApertureDiffraction::BuildAperture(std::uint32_t blades, float rotation, float circumradius)
{
    constexpr std::uint32_t N = Size;
    constexpr int Supersample = 4;
    blades = std::clamp<std::uint32_t>(blades, 3u, 16u);
    const float apothem = circumradius * std::cos(Pi / float(blades));
    std::vector<float> aperture(std::size_t(N) * N, 0.0f);

    for(std::uint32_t y = 0; y < N; ++y)
    {
        for(std::uint32_t x = 0; x < N; ++x)
        {
            int inside = 0;

            for(int sy = 0; sy < Supersample; ++sy)
            {
                for(int sx = 0; sx < Supersample; ++sx)
                {
                    const float px = float(x) + (float(sx) + 0.5f) / Supersample - float(N) * 0.5f;
                    const float py = float(y) + (float(sy) + 0.5f) / Supersample - float(N) * 0.5f;
                    bool within = true;

                    // Inside every edge: the projection on each edge normal is at most the apothem.
                    for(std::uint32_t edge = 0; edge < blades && within; ++edge)
                    {
                        const float normal = rotation + (float(edge) + 0.5f) * 2.0f * Pi / float(blades);
                        within = px * std::cos(normal) + py * std::sin(normal) <= apothem;
                    }

                    inside += within ? 1 : 0;
                }
            }

            aperture[std::size_t(y) * N + x] = float(inside) / float(Supersample * Supersample);
        }
    }

    return aperture;
}

std::vector<float> ApertureDiffraction::BuildStar(std::uint32_t blades, float rotation)
{
    constexpr std::uint32_t N = Size;
    // An aperture an eighth of the grid across puts the Airy core's first zero ~5 texels from the centre (1.22 N / D).
    const std::vector<float> aperture = BuildAperture(blades, rotation, float(N) / 8.0f);
    std::vector<std::complex<float>> field(std::size_t(N) * N);

    for(std::size_t index = 0; index < field.size(); ++index)
    {
        field[index] = {aperture[index], 0.0f};
    }

    for(std::uint32_t row = 0; row < N; ++row)
    {
        Fft(field.data() + std::size_t(row) * N, N, 1);
    }

    for(std::uint32_t column = 0; column < N; ++column)
    {
        Fft(field.data() + column, N, N);
    }

    // The point spread function |F|^2, centred (fftshift).
    std::vector<float> spread(std::size_t(N) * N);

    for(std::uint32_t y = 0; y < N; ++y)
    {
        for(std::uint32_t x = 0; x < N; ++x)
        {
            const std::complex<float> value = field[std::size_t((y + N / 2) % N) * N + (x + N / 2) % N];
            spread[std::size_t(y) * N + x] = std::norm(value);
        }
    }

    // Spread over the spectrum: at wavelength l the pattern is the reference one scaled by l / 550 nm (energy kept per wavelength).
    std::vector<float> star(std::size_t(N) * N * 4, 0.0f);
    constexpr int Wavelengths = 16;
    float weightSums[3] = {};
    const float centre = float(N) * 0.5f;

    for(int band = 0; band < Wavelengths; ++band)
    {
        const float nanometres = 410.0f + 280.0f * (float(band) + 0.5f) / float(Wavelengths);
        const float scale = nanometres / 550.0f;
        const float weights[3] = {Sensitivity(0, nanometres), Sensitivity(1, nanometres), Sensitivity(2, nanometres)};

        for(int channel = 0; channel < 3; ++channel)
        {
            weightSums[channel] += weights[channel];
        }

        for(std::uint32_t y = 0; y < N; ++y)
        {
            for(std::uint32_t x = 0; x < N; ++x)
            {
                const float value = Sample(spread, centre + (float(x) - centre) / scale, centre + (float(y) - centre) / scale) /
                    (scale * scale);

                for(int channel = 0; channel < 3; ++channel)
                {
                    star[(std::size_t(y) * N + x) * 4 + channel] += value * weights[channel];
                }
            }
        }
    }

    // Without the core (the sun's own image, drawn by the sky) and faded out before the texture's edge; then each channel sums to 1.
    double sums[3] = {};

    for(std::uint32_t y = 0; y < N; ++y)
    {
        for(std::uint32_t x = 0; x < N; ++x)
        {
            // Texel (N / 2, N / 2) is the pattern's centre (the zero frequency after the shift).
            const float dx = float(x) - centre;
            const float dy = float(y) - centre;
            const float radius = std::sqrt(dx * dx + dy * dy);
            const float mask = Smoothstep(6.0f, 12.0f, radius) * (1.0f - Smoothstep(centre * 0.75f, centre, radius));
            float* texel = &star[(std::size_t(y) * N + x) * 4];

            for(int channel = 0; channel < 3; ++channel)
            {
                texel[channel] *= mask / weightSums[channel];
                sums[channel] += texel[channel];
            }

            texel[3] = 1.0f;
        }
    }

    for(std::size_t texel = 0; texel < std::size_t(N) * N; ++texel)
    {
        for(int channel = 0; channel < 3; ++channel)
        {
            star[texel * 4 + channel] = sums[channel] > 0.0 ? float(star[texel * 4 + channel] / sums[channel]) : 0.0f;
        }
    }

    return star;
}
