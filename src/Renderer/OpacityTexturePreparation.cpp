#include "Renderer/OpacityTexturePreparation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <utility>

namespace
{
    std::uint8_t Quantize(float value)
    {
        const float clamped = std::clamp(value, 0.0f, 1.0f);
        return static_cast<std::uint8_t>(std::floor(clamped * 255.0f + 0.5f));
    }

    // The 2x2 box average of a level (a 1-texel edge on odd sizes repeats its last row or column).
    std::vector<float> Downsample(const std::vector<float>& source, unsigned int width, unsigned int height,
        unsigned int nextWidth, unsigned int nextHeight)
    {
        std::vector<float> next(static_cast<std::size_t>(nextWidth) * nextHeight);

        for(unsigned int y = 0; y < nextHeight; ++y)
        {
            const unsigned int top = (std::min)(y * 2u, height - 1u);
            const unsigned int bottom = (std::min)(y * 2u + 1u, height - 1u);

            for(unsigned int x = 0; x < nextWidth; ++x)
            {
                const unsigned int left = (std::min)(x * 2u, width - 1u);
                const unsigned int right = (std::min)(x * 2u + 1u, width - 1u);
                const float sum = source[static_cast<std::size_t>(top) * width + left] +
                    source[static_cast<std::size_t>(top) * width + right] +
                    source[static_cast<std::size_t>(bottom) * width + left] +
                    source[static_cast<std::size_t>(bottom) * width + right];
                next[static_cast<std::size_t>(y) * nextWidth + x] = sum * 0.25f;
            }
        }

        return next;
    }

    // The scale on a level's opacity that keeps the number of texels at or above the reference cutoff (after 8-bit
    // quantization) as close as it can get to targetCount. With v the targetCount-th largest value, scaling by cutoff / v
    // puts v exactly on the cutoff, so the texels at or above v pass. Texels equal to v pass or fail together, so when
    // many share it (thin strands averaged to the same value), the closer of "all of them pass" and "none of them pass"
    // wins: a fence's strands fade in the distance rather than fill in to a solid wall.
    float CoverageScale(const std::vector<float>& values, std::size_t targetCount)
    {
        const float cutoff = OpacityTexturePreparation::ReferenceCutoff;

        if(values.empty())
        {
            return 1.0f;
        }

        if(targetCount == 0)
        {
            const float maximum = *std::max_element(values.begin(), values.end());

            if(maximum <= 0.0f)
            {
                return 1.0f;
            }

            return (std::min)(1.0f, cutoff * 0.998f / maximum);
        }

        std::vector<float> ordered = values;
        const std::size_t index = (std::min)(targetCount, ordered.size()) - 1;
        std::nth_element(ordered.begin(), ordered.begin() + static_cast<std::ptrdiff_t>(index), ordered.end(),
            std::greater<float>());
        float pivot = ordered[index];

        // Texels at 0 can never be covered; aim at the smallest positive value instead.
        if(pivot <= 0.0f)
        {
            pivot = std::numeric_limits<float>::max();

            for(const float value : values)
            {
                if(value > 0.0f)
                {
                    pivot = (std::min)(pivot, value);
                }
            }

            if(pivot == std::numeric_limits<float>::max())
            {
                return 1.0f;
            }
        }

        // Texels at or above the pivot pass (at least targetCount); the alternative is the next larger value, which
        // leaves the pivot's ties below the cutoff (fewer than targetCount pass).
        std::size_t atOrAbovePivot = 0;
        float nextLarger = std::numeric_limits<float>::max();

        for(const float value : values)
        {
            if(value >= pivot)
            {
                ++atOrAbovePivot;
            }

            if(value > pivot)
            {
                nextLarger = (std::min)(nextLarger, value);
            }
        }

        // A hair above cutoff / value, so float rounding cannot drop the value itself below the 8-bit cutoff.
        const float includePivot = cutoff / pivot * 1.0001f;
        const std::size_t overshoot = atOrAbovePivot - (std::min)(atOrAbovePivot, targetCount);

        if(overshoot == 0)
        {
            return includePivot;
        }

        std::size_t aboveNext = 0;

        if(nextLarger != std::numeric_limits<float>::max())
        {
            for(const float value : values)
            {
                aboveNext += value >= nextLarger ? 1u : 0u;
            }
        }

        const std::size_t undershoot = targetCount - (std::min)(targetCount, aboveNext);

        if(overshoot <= undershoot)
        {
            return includePivot;
        }

        // Nothing passes when the pivot is already the largest value: keep everything just under the cutoff.
        return nextLarger == std::numeric_limits<float>::max() ? cutoff * 0.998f / pivot :
            cutoff / nextLarger * 1.0001f;
    }

    // Fence fix (2026-12-04): a level whose coverage the scale above cannot match. Thin strands (a chain-link fence is ~5%
    // wire) average to many equal values in the smaller mips, so the scale can only let all of them pass or none of them,
    // and none won: the fence vanished from mip 5 on. Here the level is dithered instead (alpha distribution, Wyman and
    // Yuksel 2018): each texel's pass probability is its box-filtered opacity times one factor, serpentine Floyd-Steinberg
    // error diffusion decides which texels pass, and the count is then corrected to exactly targetCount (most nearly
    // passing texels first). Passing texels are 255 and the rest 0, so the alpha test and the coverage agree. The temporal
    // upscaler blends the dots into the fence's true density. Mip 0 is never dithered.
    std::vector<std::uint8_t> DitherCoverage(const std::vector<float>& values, unsigned int width, unsigned int height,
        std::size_t targetCount)
    {
        const std::size_t count = values.size();
        std::vector<std::uint8_t> result(count, 0);
        double sum = 0.0;

        for(const float value : values)
        {
            sum += value;
        }

        if(targetCount == 0 || sum <= 0.0)
        {
            return result;
        }

        const double factor = static_cast<double>(targetCount) / sum;
        std::vector<double> error(count, 0.0);
        // The diffused value each texel was decided on (pass when >= 0.5), kept to rank the correction below.
        std::vector<double> decided(count, 0.0);
        std::size_t passed = 0;

        for(unsigned int y = 0; y < height; ++y)
        {
            const bool leftToRight = (y % 2u) == 0u;

            for(unsigned int step = 0; step < width; ++step)
            {
                const unsigned int x = leftToRight ? step : width - 1u - step;
                const std::size_t index = static_cast<std::size_t>(y) * width + x;
                const double probability = (std::min)(1.0, static_cast<double>(values[index]) * factor);
                const double value = values[index] > 0.0f ? probability + error[index] : 0.0;
                const bool pass = values[index] > 0.0f && value >= 0.5;
                decided[index] = values[index] > 0.0f ? value : -std::numeric_limits<double>::max();
                result[index] = pass ? 255 : 0;
                passed += pass ? 1u : 0u;

                // Texels at 0 take no error (empty space stays empty); the error goes to the next texels.
                const double residual = values[index] > 0.0f ? value - (pass ? 1.0 : 0.0) : 0.0;
                const int forward = leftToRight ? 1 : -1;
                const auto spread = [&](int dx, int dy, double weight)
                {
                    const int nx = static_cast<int>(x) + dx;
                    const int ny = static_cast<int>(y) + dy;

                    if(nx >= 0 && nx < static_cast<int>(width) && ny < static_cast<int>(height))
                    {
                        error[static_cast<std::size_t>(ny) * width + static_cast<std::size_t>(nx)] += residual * weight;
                    }
                };
                spread(forward, 0, 7.0 / 16.0);
                spread(-forward, 1, 3.0 / 16.0);
                spread(0, 1, 5.0 / 16.0);
                spread(forward, 1, 1.0 / 16.0);
            }
        }

        // Exactly targetCount (as far as the non-zero texels allow): add the failing texels nearest to passing, or drop the
        // passing ones furthest from it. Ties keep the lower index, so the result is deterministic.
        std::vector<std::size_t> order(count);

        for(std::size_t index = 0; index < count; ++index)
        {
            order[index] = index;
        }

        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return decided[a] > decided[b]; });

        for(std::size_t rank = 0; rank < count && passed < targetCount; ++rank)
        {
            const std::size_t index = order[rank];

            if(result[index] == 0 && values[index] > 0.0f)
            {
                result[index] = 255;
                ++passed;
            }
        }

        for(std::size_t rank = count; rank > 0 && passed > targetCount; --rank)
        {
            const std::size_t index = order[rank - 1];

            if(result[index] != 0)
            {
                result[index] = 0;
                --passed;
            }
        }

        return result;
    }
}

namespace OpacityTexturePreparation
{
    Source ChooseSource(const std::vector<std::uint8_t>& rgba, bool hasAlphaChannel)
    {
        // A texel passes the alpha test at the reference cutoff when its value is at least this (Coverage's rule).
        const std::uint8_t firstPassingValue =
            static_cast<std::uint8_t>(std::ceil(ReferenceCutoff * 255.0f));
        bool greyscale = true;
        bool redCuts = false;
        bool alphaCuts = false;

        for(std::size_t texel = 0; texel + 3 < rgba.size(); texel += 4)
        {
            greyscale = greyscale && rgba[texel] == rgba[texel + 1] && rgba[texel] == rgba[texel + 2];
            redCuts = redCuts || rgba[texel] < firstPassingValue;
            alphaCuts = alphaCuts || rgba[texel + 3] < firstPassingValue;
        }

        // A greyscale mask saved as RGBA with an unused, (near-)opaque alpha (Poly Haven's
        // jacaranda_tree_leaves_alpha_2k.png: mask in RGB, alpha 224..255) holds its opacity in red, like the same mask
        // saved without alpha. Taking its alpha made every leaf card solid.
        if(hasAlphaChannel && !alphaCuts && greyscale && redCuts)
        {
            return Source::Red;
        }

        if(hasAlphaChannel)
        {
            return Source::Alpha;
        }

        return greyscale ? Source::Red : Source::Opaque;
    }

    std::vector<Level> BuildMipChain(const std::vector<std::uint8_t>& rgba, unsigned int width, unsigned int height,
        Source source)
    {
        std::vector<Level> levels;

        if(width == 0 || height == 0 || rgba.size() < static_cast<std::size_t>(width) * height * 4)
        {
            return levels;
        }

        // Mip 0, exactly as the source.
        const std::size_t texelCount = static_cast<std::size_t>(width) * height;
        Level top{width, height, std::vector<std::uint8_t>(texelCount)};
        std::vector<float> unscaled(texelCount);

        for(std::size_t texel = 0; texel < texelCount; ++texel)
        {
            std::uint8_t value = 255;

            if(source == Source::Alpha)
            {
                value = rgba[texel * 4 + 3];
            }
            else if(source == Source::Red)
            {
                value = rgba[texel * 4];
            }

            top.values[texel] = value;
            unscaled[texel] = static_cast<float>(value) / 255.0f;
        }

        const double referenceCoverage = Coverage(top, ReferenceCutoff);
        levels.push_back(std::move(top));

        // Smaller mips: box-filtered from the unscaled level above (scaling never compounds), then scaled to keep mip 0's
        // coverage.
        unsigned int levelWidth = width;
        unsigned int levelHeight = height;

        while(levelWidth > 1 || levelHeight > 1)
        {
            const unsigned int nextWidth = (std::max)(1u, levelWidth / 2u);
            const unsigned int nextHeight = (std::max)(1u, levelHeight / 2u);
            unscaled = Downsample(unscaled, levelWidth, levelHeight, nextWidth, nextHeight);

            const std::size_t targetCount = static_cast<std::size_t>(
                std::floor(referenceCoverage * static_cast<double>(unscaled.size()) + 0.5));
            const float scale = CoverageScale(unscaled, targetCount);

            Level level{nextWidth, nextHeight, std::vector<std::uint8_t>(unscaled.size())};

            for(std::size_t texel = 0; texel < unscaled.size(); ++texel)
            {
                level.values[texel] = Quantize(unscaled[texel] * scale);
            }

            // The scaled level keeps its smooth edges where it matches mip 0's coverage (leaves, most cutouts). Where it
            // misses by more than a quarter (thin strands whose texels tie), the level is dithered instead.
            const double scaledCount = Coverage(level, ReferenceCutoff) * static_cast<double>(unscaled.size());
            const double tolerance = (std::max)(0.5, static_cast<double>(targetCount) * 0.25);

            if(std::abs(scaledCount - static_cast<double>(targetCount)) > tolerance)
            {
                level.values = DitherCoverage(unscaled, nextWidth, nextHeight, targetCount);
            }

            levels.push_back(std::move(level));
            levelWidth = nextWidth;
            levelHeight = nextHeight;
        }

        return levels;
    }

    double Coverage(const Level& level, float cutoff)
    {
        if(level.values.empty())
        {
            return 0.0;
        }

        std::size_t covered = 0;

        for(const std::uint8_t value : level.values)
        {
            if(static_cast<float>(value) / 255.0f >= cutoff)
            {
                ++covered;
            }
        }

        return static_cast<double>(covered) / static_cast<double>(level.values.size());
    }

    namespace
    {
        // A texel whose decoded value lands on the other side of the reference cutoff than its source costs more than any
        // squared error, so the alpha test at 0.5 (the default cutoff, and the one coverage mips preserve) changes on as
        // few texels as possible.
        constexpr std::uint64_t CutoffFlipPenalty = 1ull << 32;

        // A block's encoding: endpoints, 3-bit codes, and its squared error in units of 1/(35^2) (both modes compare).
        struct BlockEncoding
        {
            std::uint8_t red0 = 0;
            std::uint8_t red1 = 0;
            std::array<std::uint8_t, 16> codes{};
            std::uint64_t error = (std::numeric_limits<std::uint64_t>::max)();
        };

        // Eight-value mode (red0 > red1): code 0 = red0, 1 = red1, 2..7 = ((8 - c) red0 + (c - 1) red1) / 7. Values on the
        // line are evenly spaced, so the nearest is one of the two around the texel's position (exact integer test).
        void TryEightValues(const std::array<std::uint8_t, 16>& texels, int red0, int red1, BlockEncoding& best)
        {
            BlockEncoding candidate;
            candidate.red0 = static_cast<std::uint8_t>(red0);
            candidate.red1 = static_cast<std::uint8_t>(red1);
            candidate.error = 0;
            const int span = red0 - red1;

            for(std::size_t texel = 0; texel < 16; ++texel)
            {
                // Step t from red1 (t = 0) to red0 (t = 7): value * 7 = t red0 + (7 - t) red1.
                const int scaled = 7 * static_cast<int>(texels[texel]);
                const bool solid = texels[texel] >= 128;
                const int lower = std::clamp((scaled - 7 * red1) / span, 0, 7);
                int bestStep = lower;
                std::int64_t bestError = (std::numeric_limits<std::int64_t>::max)();

                for(int step = lower; step <= (std::min)(lower + 1, 7); ++step)
                {
                    // value * 7 * 2 >= 255 * 7 decodes at or above 0.5.
                    const int value = step * red0 + (7 - step) * red1;
                    const std::int64_t difference = scaled - value;
                    const std::int64_t error = difference * difference * 25 +
                        ((2 * value >= 7 * 255) != solid ? static_cast<std::int64_t>(CutoffFlipPenalty) : 0);

                    if(error < bestError)
                    {
                        bestError = error;
                        bestStep = step;
                    }
                }

                // Step 7 is red0 (code 0), step 0 red1 (code 1), step s otherwise code 8 - s.
                candidate.codes[texel] = static_cast<std::uint8_t>(bestStep == 7 ? 0 : bestStep == 0 ? 1 : 8 - bestStep);
                candidate.error += static_cast<std::uint64_t>(bestError); // (7v)^2 units * 25 = (35v)^2 units
            }

            if(candidate.error < best.error)
            {
                best = candidate;
            }
        }

        // Six-value mode (red0 <= red1): code 0 = red0, 1 = red1, 2..5 = ((6 - c) red0 + (c - 1) red1) / 5, 6 = 0, 7 = 255.
        void TrySixValues(const std::array<std::uint8_t, 16>& texels, int red0, int red1, BlockEncoding& best)
        {
            BlockEncoding candidate;
            candidate.red0 = static_cast<std::uint8_t>(red0);
            candidate.red1 = static_cast<std::uint8_t>(red1);
            candidate.error = 0;
            const int span = red1 - red0;

            for(std::size_t texel = 0; texel < 16; ++texel)
            {
                // Step t from red0 (t = 0) to red1 (t = 5): value * 5 = (5 - t) red0 + t red1.
                const int scaled = 5 * static_cast<int>(texels[texel]);
                const bool solid = texels[texel] >= 128;
                const int lower = span > 0 ? std::clamp((scaled - 5 * red0) / span, 0, 5) : 0;
                std::uint8_t bestCode = 0;
                std::int64_t bestError = (std::numeric_limits<std::int64_t>::max)();

                for(int step = lower; step <= (std::min)(lower + 1, 5); ++step)
                {
                    const int value = (5 - step) * red0 + step * red1;
                    const std::int64_t difference = scaled - value;
                    const std::int64_t error = difference * difference * 49 +
                        ((2 * value >= 5 * 255) != solid ? static_cast<std::int64_t>(CutoffFlipPenalty) : 0);

                    if(error < bestError)
                    {
                        bestError = error;
                        bestCode = static_cast<std::uint8_t>(step == 0 ? 0 : step == 5 ? 1 : step + 1);
                    }
                }

                for(const auto& [code, value] : {std::pair<std::uint8_t, int>{6, 0}, std::pair<std::uint8_t, int>{7, 255}})
                {
                    const std::int64_t difference = scaled - 5 * value;
                    const std::int64_t error = difference * difference * 49 +
                        ((value >= 128) != solid ? static_cast<std::int64_t>(CutoffFlipPenalty) : 0);

                    if(error < bestError)
                    {
                        bestError = error;
                        bestCode = code;
                    }
                }

                candidate.codes[texel] = bestCode;
                candidate.error += static_cast<std::uint64_t>(bestError); // (5v)^2 units * 49 = (35v)^2 units
            }

            if(candidate.error < best.error)
            {
                best = candidate;
            }
        }

        BlockEncoding EncodeBlock(const std::array<std::uint8_t, 16>& texels)
        {
            const auto [minimum, maximum] = std::minmax_element(texels.begin(), texels.end());
            BlockEncoding best;

            if(*minimum == *maximum)
            {
                best.red0 = best.red1 = *minimum; // six-value mode, every code 0: exact
                best.error = 0;
                return best;
            }

            // Endpoints around the range (an endpoint a little inside the range often fits the interpolated steps better).
            constexpr int Outside = 2;
            constexpr int Inside = 4;
            const int low = *minimum;
            const int high = *maximum;

            for(int red0 = (std::min)(high + Outside, 255); red0 >= (std::max)(high - Inside, 1); --red0)
            {
                for(int red1 = (std::max)(low - Outside, 0); red1 <= (std::min)(low + Inside, 254) && red1 < red0; ++red1)
                {
                    TryEightValues(texels, red0, red1, best);
                }
            }

            // The six-value mode fits the texels other than 0 and 255, which it holds exactly.
            int interiorLow = 256;
            int interiorHigh = -1;

            for(const std::uint8_t value : texels)
            {
                if(value != 0 && value != 255)
                {
                    interiorLow = (std::min)(interiorLow, static_cast<int>(value));
                    interiorHigh = (std::max)(interiorHigh, static_cast<int>(value));
                }
            }

            if(interiorHigh < 0)
            {
                TrySixValues(texels, 0, 255, best);
            }
            else
            {
                for(int red0 = (std::max)(interiorLow - Outside, 0); red0 <= (std::min)(interiorLow + Inside, interiorHigh); ++red0)
                {
                    for(int red1 = (std::min)(interiorHigh + Outside, 255); red1 >= (std::max)(interiorHigh - Inside, red0); --red1)
                    {
                        TrySixValues(texels, red0, red1, best);
                    }
                }
            }

            return best;
        }
    }

    std::vector<std::uint8_t> EncodeBC4(const Level& level)
    {
        const unsigned int blocksX = (std::max)(1u, (level.width + 3) / 4);
        const unsigned int blocksY = (std::max)(1u, (level.height + 3) / 4);
        std::vector<std::uint8_t> blocks(static_cast<std::size_t>(blocksX) * blocksY * 8);

        if(level.width == 0 || level.height == 0 || level.values.size() != static_cast<std::size_t>(level.width) * level.height)
        {
            return {};
        }

        for(unsigned int by = 0; by < blocksY; ++by)
        {
            for(unsigned int bx = 0; bx < blocksX; ++bx)
            {
                std::array<std::uint8_t, 16> texels{};

                for(unsigned int y = 0; y < 4; ++y)
                {
                    const unsigned int sy = (std::min)(by * 4 + y, level.height - 1);

                    for(unsigned int x = 0; x < 4; ++x)
                    {
                        const unsigned int sx = (std::min)(bx * 4 + x, level.width - 1);
                        texels[y * 4 + x] = level.values[static_cast<std::size_t>(sy) * level.width + sx];
                    }
                }

                const BlockEncoding encoding = EncodeBlock(texels);
                std::uint8_t* out = blocks.data() + (static_cast<std::size_t>(by) * blocksX + bx) * 8;
                out[0] = encoding.red0;
                out[1] = encoding.red1;
                std::uint64_t bits = 0;

                for(std::size_t texel = 0; texel < 16; ++texel)
                {
                    bits |= static_cast<std::uint64_t>(encoding.codes[texel] & 7) << (3 * texel);
                }

                for(std::size_t byte = 0; byte < 6; ++byte)
                {
                    out[2 + byte] = static_cast<std::uint8_t>(bits >> (8 * byte));
                }
            }
        }

        return blocks;
    }
}
