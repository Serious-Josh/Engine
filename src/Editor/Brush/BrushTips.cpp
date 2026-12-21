#include "Editor/Brush/BrushTips.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <numbers>

namespace Brush
{
    namespace
    {
        // A small deterministic generator for the built-in tips (the same image every run).
        struct TipRandom
        {
            std::uint32_t state;

            float Next()
            {
                state ^= state << 13u;
                state ^= state >> 17u;
                state ^= state << 5u;
                return static_cast<float>(state & 0xFFFFFFu) / 16777216.0f;
            }
        };

        float SmoothStep(float edge0, float edge1, float x)
        {
            const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        // A soft disc of `radius` (in cells) at (centreX, centreY), kept as the larger of it and what is there.
        void AddDisc(TipImage& image, float centreX, float centreY, float radius, float strength)
        {
            for(int y = 0; y < image.height; ++y)
            {
                for(int x = 0; x < image.width; ++x)
                {
                    const float distance = std::hypot(static_cast<float>(x) + 0.5f - centreX, static_cast<float>(y) + 0.5f - centreY);
                    const float value = strength * SmoothStep(radius, radius * 0.6f, distance);
                    float& cell = image.coverage[static_cast<std::size_t>(y * image.width + x)];
                    cell = (std::max)(cell, value);
                }
            }
        }

        // A run down the image from (x, top) to `bottom` (cells): `width` wide at the top, narrowing and fading to its end,
        // wandering sideways a little.
        void AddRun(TipImage& image, float x, float top, float bottom, float width, float strength, TipRandom& random)
        {
            const float phase = random.Next() * 6.2831853f;
            const float wander = 0.6f + random.Next();

            for(int y = static_cast<int>(top); y < image.height && static_cast<float>(y) < bottom; ++y)
            {
                const float along = (static_cast<float>(y) - top) / (std::max)(bottom - top, 1.0f);
                const float centre = x + wander * std::sin(phase + along * 5.0f);
                const float halfWidth = 0.5f * width * (1.0f - 0.6f * along);
                const float fade = strength * (1.0f - SmoothStep(0.55f, 1.0f, along));

                for(int column = 0; column < image.width; ++column)
                {
                    const float distance = std::abs(static_cast<float>(column) + 0.5f - centre);
                    const float value = fade * SmoothStep(halfWidth + 0.75f, (std::max)(halfWidth - 0.75f, 0.0f), distance);
                    float& cell = image.coverage[static_cast<std::size_t>(y * image.width + column)];
                    cell = (std::max)(cell, value);
                }
            }
        }

        TipImage EmptyTip(int width, int height)
        {
            TipImage image;
            image.width = width;
            image.height = height;
            image.coverage.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0.0f);
            return image;
        }

        // Leak: a soft stain along the top with uneven runs of different lengths below it (water down a wall).
        TipImage MakeLeak()
        {
            TipImage image = EmptyTip(48, 64);
            TipRandom random{0x1EAC0001u};

            for(int blob = 0; blob < 7; ++blob)
            {
                AddDisc(image, 6.0f + 6.0f * static_cast<float>(blob), 7.0f + 3.0f * random.Next(), 5.0f + 3.0f * random.Next(),
                    0.55f + 0.25f * random.Next());
            }

            for(int run = 0; run < 6; ++run)
            {
                const float x = 5.0f + 38.0f * random.Next();
                AddRun(image, x, 8.0f, 24.0f + 40.0f * random.Next(), 2.5f + 4.0f * random.Next(), 0.6f + 0.35f * random.Next(),
                    random);
            }

            return image;
        }

        // Drip: one narrow run with a bead at its end.
        TipImage MakeDrip()
        {
            TipImage image = EmptyTip(24, 64);
            TipRandom random{0xD819u};
            AddDisc(image, 12.0f, 6.0f, 6.0f, 0.8f);
            AddRun(image, 12.0f, 6.0f, 54.0f, 5.0f, 0.9f, random);
            AddDisc(image, 12.0f + std::sin(5.0f) * 0.8f, 54.0f, 3.2f, 0.95f);
            return image;
        }

        // Splatter: a ragged central blot and droplets thrown around it, smaller further out.
        TipImage MakeSplatter()
        {
            TipImage image = EmptyTip(64, 64);
            TipRandom random{0x5A1A77E5u};
            AddDisc(image, 32.0f, 32.0f, 10.0f, 1.0f);

            for(int lobe = 0; lobe < 9; ++lobe)
            {
                const float angle = 2.0f * std::numbers::pi_v<float> * random.Next();
                const float distance = 7.0f + 6.0f * random.Next();
                AddDisc(image, 32.0f + std::cos(angle) * distance, 32.0f + std::sin(angle) * distance, 4.0f + 3.0f * random.Next(),
                    0.9f);
            }

            for(int droplet = 0; droplet < 40; ++droplet)
            {
                const float angle = 2.0f * std::numbers::pi_v<float> * random.Next();
                const float distance = 14.0f + 16.0f * std::sqrt(random.Next());
                const float size = (std::max)(0.9f, 3.0f * (1.0f - (distance - 14.0f) / 18.0f) * random.Next());
                AddDisc(image, 32.0f + std::cos(angle) * distance, 32.0f + std::sin(angle) * distance, size,
                    0.6f + 0.4f * random.Next());
            }

            return image;
        }
    }

    float TipImage::Sample(float u, float v) const
    {
        if(width <= 0 || height <= 0 || u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f)
        {
            return 0.0f;
        }

        const float x = std::clamp(u * static_cast<float>(width) - 0.5f, 0.0f, static_cast<float>(width - 1));
        const float y = std::clamp(v * static_cast<float>(height) - 0.5f, 0.0f, static_cast<float>(height - 1));
        const int x0 = static_cast<int>(x);
        const int y0 = static_cast<int>(y);
        const int x1 = (std::min)(x0 + 1, width - 1);
        const int y1 = (std::min)(y0 + 1, height - 1);
        const float fx = x - static_cast<float>(x0);
        const float fy = y - static_cast<float>(y0);
        const auto at = [this](int column, int row)
        {
            return coverage[static_cast<std::size_t>(row * width + column)];
        };
        const float top = at(x0, y0) + (at(x1, y0) - at(x0, y0)) * fx;
        const float bottom = at(x0, y1) + (at(x1, y1) - at(x0, y1)) * fx;
        return top + (bottom - top) * fy;
    }

    std::vector<std::string> BuiltInTipNames()
    {
        return {"Leak", "Drip", "Splatter"};
    }

    std::shared_ptr<const TipImage> BuiltInTip(std::string_view reference)
    {
        if(!reference.starts_with(BuiltInTipPrefix))
        {
            return nullptr;
        }

        static std::mutex mutex;
        static std::array<std::shared_ptr<const TipImage>, 3> tips;
        const std::string_view name = reference.substr(BuiltInTipPrefix.size());
        const std::vector<std::string> names = BuiltInTipNames();
        const auto found = std::find(names.begin(), names.end(), name);

        if(found == names.end())
        {
            return nullptr;
        }

        const std::size_t index = static_cast<std::size_t>(found - names.begin());
        const std::lock_guard lock(mutex);

        if(!tips[index])
        {
            tips[index] = std::make_shared<const TipImage>(index == 0 ? MakeLeak() : index == 1 ? MakeDrip() : MakeSplatter());
        }

        return tips[index];
    }

    std::shared_ptr<const TipImage> TipFromPixels(const unsigned char* pixels, int width, int height, int channels,
        TipChannel channel, bool invert)
    {
        if(pixels == nullptr || width <= 0 || height <= 0 || channels < 1 || channels > 4)
        {
            return nullptr;
        }

        // Stage 1: each pixel's value.
        const auto value = [&](int x, int y)
        {
            const unsigned char* pixel = pixels + (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                static_cast<std::size_t>(x)) * static_cast<std::size_t>(channels);
            float read = 0.0f;

            if(channel == TipChannel::Alpha)
            {
                read = channels == 4 ? pixel[3] / 255.0f : channels == 2 ? pixel[1] / 255.0f : 1.0f;
            }
            else if(channel == TipChannel::Red || channels < 3)
            {
                read = pixel[0] / 255.0f;
            }
            else
            {
                read = (0.2126f * pixel[0] + 0.7152f * pixel[1] + 0.0722f * pixel[2]) / 255.0f;
            }

            return invert ? 1.0f - read : read;
        };

        // Stage 2: box-filtered down to the limit on the long side.
        const float scale = (std::min)(1.0f, static_cast<float>(TipImageLimit) / static_cast<float>((std::max)(width, height)));
        auto tip = std::make_shared<TipImage>(EmptyTip((std::max)(1, static_cast<int>(std::lround(width * scale))),
            (std::max)(1, static_cast<int>(std::lround(height * scale)))));

        for(int y = 0; y < tip->height; ++y)
        {
            const int top = y * height / tip->height;
            const int bottom = (std::max)(top + 1, (y + 1) * height / tip->height);

            for(int x = 0; x < tip->width; ++x)
            {
                const int left = x * width / tip->width;
                const int right = (std::max)(left + 1, (x + 1) * width / tip->width);
                float sum = 0.0f;

                for(int row = top; row < bottom; ++row)
                {
                    for(int column = left; column < right; ++column)
                    {
                        sum += value(column, row);
                    }
                }

                tip->coverage[static_cast<std::size_t>(y * tip->width + x)] = sum /
                    static_cast<float>((bottom - top) * (right - left));
            }
        }

        return tip;
    }
}
