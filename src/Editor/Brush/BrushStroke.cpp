#include "Editor/Brush/BrushStroke.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace Brush
{
    namespace
    {
        // A row of samples overlaps by this much of their radius, so it reads as one shape.
        constexpr float RowSpacing = 0.8f;
        // At that spacing a point on a row gathers about 1 / RowWeightScale of one sample's weight (the profile 1 - d^2/r^2
        // integrated over the step), so each sample gives that much less.
        constexpr float RowWeightScale = 0.6f;
        // An image tip's samples reach this many grid steps, so neighbours overlap into a smooth deposit.
        constexpr float TipSampleOverlap = 1.25f;

        // A deterministic xorshift in [0, 1).
        float NextRandom(std::uint32_t& state)
        {
            state ^= state << 13u;
            state ^= state >> 17u;
            state ^= state << 5u;
            return static_cast<float>(state >> 8u) / 16777216.0f;
        }

        // `minimum`: the smallest sample radius the dab's target takes (MakeDab's minimumRadius).
        Sample MakeSample(const Settings& settings, const Vector3& position, float radius, float share, float minimum)
        {
            return Sample{position, (std::max)(radius, minimum), std::clamp(settings.hardness, 0.0f, 0.95f),
                std::clamp(settings.flow, 0.01f, 1.0f) * std::clamp(share, 0.0f, 1.0f)};
        }

        // The tip's long axis in the surface's plane: its angle, mirrored by the flips.
        Vector3 TipAxis(const Settings& settings, const SurfaceFrame& frame)
        {
            float angle = settings.angleDegrees * std::numbers::pi_v<float> / 180.0f;
            angle = settings.flipX ? std::numbers::pi_v<float> - angle : angle;
            angle = settings.flipY ? -angle : angle;
            return frame.tangent * std::cos(angle) + frame.bitangent * std::sin(angle);
        }

        // One tip at `centre` with long radius `radius`: one sample when round, else a row along the tip's axis whose ends
        // reach the long radius.
        void AppendTip(std::vector<Sample>& samples, const Settings& settings, const Vector3& centre, const Vector3& axis,
            float radius, float minimum)
        {
            const float roundness = std::clamp(settings.roundness, 0.1f, 1.0f);
            const float shortRadius = (std::max)(radius * roundness, minimum);

            if(roundness >= 0.95f || shortRadius >= radius)
            {
                samples.push_back(MakeSample(settings, centre, radius, 1.0f, minimum));
                return;
            }

            const float reach = radius - shortRadius;
            const int perSide = (std::min)((TipSamplesLimit - 1) / 2,
                (std::max)(1, static_cast<int>(std::ceil(reach / (shortRadius * RowSpacing)))));
            const float step = reach / static_cast<float>(perSide);

            for(int index = -perSide; index <= perSide; ++index)
            {
                samples.push_back(MakeSample(settings, centre + axis * (step * static_cast<float>(index)), shortRadius,
                    RowWeightScale, minimum));
            }
        }

        // A tip image across a tip at `centre`: a grid of samples over the image's rectangle (`radius` from the centre across,
        // the image's aspect times the roundness down), each weighted by the image under it. The angle turns the rectangle and
        // the flips mirror the image. With build-up the samples' weights are scaled so overlapping ones sum to the image.
        void AppendImageTip(std::vector<Sample>& samples, const Settings& settings, const Vector3& centre, const SurfaceFrame& frame,
            const Vector3& normal, float radius, const TipImage& tip, float minimum)
        {
            if(tip.width <= 0 || tip.height <= 0)
            {
                return;
            }

            const float angle = settings.angleDegrees * std::numbers::pi_v<float> / 180.0f;
            const Vector3 across = frame.tangent * std::cos(angle) + frame.bitangent * std::sin(angle);
            const Vector3 up = Vector3::Cross(normal, across).Normalized();
            const float halfWidth = radius;
            const float halfHeight = radius * std::clamp(settings.roundness, 0.1f, 1.0f) * static_cast<float>(tip.height) /
                static_cast<float>(tip.width);
            const float step = (std::max)(2.0f * (std::max)(halfWidth, halfHeight) / static_cast<float>(TipGridLimit),
                minimum * 0.8f);
            const int columns = (std::max)(1, static_cast<int>(std::ceil(2.0f * halfWidth / step)));
            const int rows = (std::max)(1, static_cast<int>(std::ceil(2.0f * halfHeight / step)));
            const float sampleRadius = (std::max)(step * TipSampleOverlap, minimum);
            // A point inside the grid gathers about pi r^2 / (2 step^2) of one sample's weight (the profile 1 - d^2/r^2).
            const float gathered = std::numbers::pi_v<float> * sampleRadius * sampleRadius / (2.0f * step * step);
            const float weightScale = settings.buildUp ? 1.0f / (std::max)(gathered, 1.0f) : 1.0f;
            const float flow = std::clamp(settings.flow, 0.01f, 1.0f);

            for(int row = 0; row < rows; ++row)
            {
                const float v = (static_cast<float>(row) + 0.5f) / static_cast<float>(rows);

                for(int column = 0; column < columns; ++column)
                {
                    const float u = (static_cast<float>(column) + 0.5f) / static_cast<float>(columns);
                    const float value = tip.Sample(settings.flipX ? 1.0f - u : u, settings.flipY ? 1.0f - v : v);

                    if(value < TipCoverageFloor)
                    {
                        continue;
                    }

                    const Vector3 position = centre + across * ((2.0f * u - 1.0f) * halfWidth) - up * ((2.0f * v - 1.0f) * halfHeight);
                    samples.push_back(Sample{position, sampleRadius, 0.0f, flow * value * weightScale});
                }
            }
        }

        // StreaksPerDab runs from across the tip along `direction`, uneven and fading.
        void AppendStreaks(std::vector<Sample>& samples, const Settings& settings, const Vector3& point, const Vector3& normal,
            const Vector3& direction, float radius, std::uint32_t& state, float minimum)
        {
            const Vector3 across = Vector3::Cross(normal, direction).Normalized() * (settings.flipX ? -1.0f : 1.0f);
            const float streakRadius = (std::max)(radius * 0.18f, minimum);
            const float step = streakRadius * RowSpacing;

            for(int streak = 0; streak < StreaksPerDab; ++streak)
            {
                // Where the streak starts (spread across the tip, a little above the cursor) and how far it runs.
                const float offset = (NextRandom(state) * 2.0f - 1.0f) * radius * 0.8f;
                const float length = radius * (1.0f + 2.0f * NextRandom(state));
                const Vector3 start = point + across * offset - direction * (radius * 0.3f);
                const int count = (std::min)(SamplesPerStreakLimit, (std::max)(1, static_cast<int>(std::ceil(length / step))));

                for(int index = 0; index < count; ++index)
                {
                    const float along = static_cast<float>(index) / static_cast<float>(count);
                    const float unevenWeight = 0.6f + 0.4f * NextRandom(state);
                    const float unevenWidth = 0.8f + 0.4f * NextRandom(state);
                    const Vector3 centre = start + direction * (step * static_cast<float>(index)) +
                        across * (streakRadius * 0.25f * (NextRandom(state) * 2.0f - 1.0f));
                    samples.push_back(MakeSample(settings, centre, streakRadius * unevenWidth, (1.0f - along) * unevenWeight,
                        minimum));
                }
            }
        }

        float ReadFloat(const nlohmann::json& json, const char* key, float fallback, float low, float high)
        {
            const auto member = json.find(key);
            return member != json.end() && member->is_number() ? std::clamp(member->get<float>(), low, high) : fallback;
        }

        bool ReadBool(const nlohmann::json& json, const char* key, bool fallback)
        {
            const auto member = json.find(key);
            return member != json.end() && member->is_boolean() ? member->get<bool>() : fallback;
        }

        PreviewImage EmptyImage(int width, int height)
        {
            PreviewImage image;
            image.width = (std::max)(1, width);
            image.height = (std::max)(1, height);
            image.coverage.assign(static_cast<std::size_t>(image.width * image.height), 0.0f);
            return image;
        }

        // Adds one sample's coverage to the cells it reaches (x right, y down; positions are in metres on the wall).
        void RasterizeSample(PreviewImage& image, const Sample& sample, float cellsPerMetre, bool buildUp)
        {
            const float centreX = sample.position.x * cellsPerMetre;
            const float centreY = -sample.position.y * cellsPerMetre;
            const float radius = sample.radius * cellsPerMetre;
            const int left = (std::max)(0, static_cast<int>(std::floor(centreX - radius)));
            const int right = (std::min)(image.width - 1, static_cast<int>(std::ceil(centreX + radius)));
            const int top = (std::max)(0, static_cast<int>(std::floor(centreY - radius)));
            const int bottom = (std::min)(image.height - 1, static_cast<int>(std::ceil(centreY + radius)));
            const float hardnessScale = 1.0f / (1.0f - sample.hardness);

            for(int y = top; y <= bottom; ++y)
            {
                for(int x = left; x <= right; ++x)
                {
                    const float dx = (static_cast<float>(x) + 0.5f - centreX) / radius;
                    const float dy = (static_cast<float>(y) + 0.5f - centreY) / radius;
                    const float fraction = dx * dx + dy * dy;

                    if(fraction >= 1.0f)
                    {
                        continue;
                    }

                    const float added = (std::min)(1.0f, (1.0f - fraction) * hardnessScale) * sample.weight;
                    float& cell = image.coverage[static_cast<std::size_t>(y * image.width + x)];
                    cell = buildUp ? (std::min)(1.0f, cell + added) : (std::max)(cell, added);
                }
            }
        }
    }

    std::vector<Preset> BuiltInPresets()
    {
        std::vector<Preset> presets;
        presets.push_back({"Round soft", Settings{}, {}, true});

        Settings hard;
        hard.hardness = 0.85f;
        hard.radius = 0.3f;
        presets.push_back({"Round hard", hard, {}, true});

        Settings streaky;
        streaky.streaksEnabled = true;
        streaky.radius = 0.4f;
        presets.push_back({"Streaky", streaky, {}, true});

        Settings speckle;
        speckle.radius = 0.12f;
        speckle.hardness = 0.6f;
        speckle.scatterEnabled = true;
        speckle.scatter = 3.0f;
        speckle.scatterCount = 6;
        speckle.sizeJitter = 0.6f;
        speckle.spacing = 1.0f;
        presets.push_back({"Speckle", speckle, {}, true});

        // Texture tips (BrushTips.h): a leak along the top with runs below, one run with a bead, a splat with droplets.
        Settings leak;
        leak.radius = 0.5f;
        leak.tipTexture = std::string(BuiltInTipPrefix) + "Leak";
        leak.flow = 0.5f;
        leak.spacing = 0.6f;
        presets.push_back({"Leak", leak, {}, true});

        Settings drip;
        drip.radius = 0.15f;
        drip.tipTexture = std::string(BuiltInTipPrefix) + "Drip";
        drip.flow = 0.6f;
        drip.spacing = 1.2f;
        presets.push_back({"Drip", drip, {}, true});

        Settings splatter;
        splatter.radius = 0.4f;
        splatter.tipTexture = std::string(BuiltInTipPrefix) + "Splatter";
        splatter.flow = 0.7f;
        splatter.spacing = 1.5f;
        splatter.buildUp = false;
        presets.push_back({"Splatter", splatter, {}, true});
        return presets;
    }

    Settings SettingsForTool(const Settings& settings, Tool tool)
    {
        Settings forTool = settings;

        if(tool == Tool::Erase)
        {
            forTool.flow = settings.eraseFlow;
        }

        return forTool;
    }

    nlohmann::json ToJson(const Settings& settings)
    {
        return nlohmann::json{
            {"radius", settings.radius},
            {"hardness", settings.hardness},
            {"angleDegrees", settings.angleDegrees},
            {"roundness", settings.roundness},
            {"flipX", settings.flipX},
            {"flipY", settings.flipY},
            {"spacingEnabled", settings.spacingEnabled},
            {"spacing", settings.spacing},
            {"flow", settings.flow},
            {"scatterEnabled", settings.scatterEnabled},
            {"scatter", settings.scatter},
            {"scatterCount", settings.scatterCount},
            {"sizeJitter", settings.sizeJitter},
            {"streaksEnabled", settings.streaksEnabled},
            {"streaksAlongStroke", settings.streaksAlongStroke},
            {"smoothingEnabled", settings.smoothingEnabled},
            {"smoothing", settings.smoothing},
            {"buildUp", settings.buildUp},
            {"tipTexture", settings.tipTexture},
            {"tipChannel", static_cast<int>(settings.tipChannel)},
            {"tipInvert", settings.tipInvert},
            {"eraseFlow", settings.eraseFlow}};
    }

    Settings FromJson(const nlohmann::json& json)
    {
        Settings settings;

        if(!json.is_object())
        {
            return settings;
        }

        settings.radius = ReadFloat(json, "radius", settings.radius, MinimumRadius, MaximumRadius);
        settings.hardness = ReadFloat(json, "hardness", settings.hardness, 0.0f, 0.95f);
        settings.angleDegrees = ReadFloat(json, "angleDegrees", settings.angleDegrees, -180.0f, 180.0f);
        settings.roundness = ReadFloat(json, "roundness", settings.roundness, 0.1f, 1.0f);
        settings.flipX = ReadBool(json, "flipX", settings.flipX);
        settings.flipY = ReadBool(json, "flipY", settings.flipY);
        settings.spacingEnabled = ReadBool(json, "spacingEnabled", settings.spacingEnabled);
        settings.spacing = ReadFloat(json, "spacing", settings.spacing, 0.05f, 2.0f);
        settings.flow = ReadFloat(json, "flow", settings.flow, 0.01f, 1.0f);
        settings.scatterEnabled = ReadBool(json, "scatterEnabled", settings.scatterEnabled);
        settings.scatter = ReadFloat(json, "scatter", settings.scatter, 0.0f, 4.0f);
        settings.scatterCount = static_cast<int>(ReadFloat(json, "scatterCount", static_cast<float>(settings.scatterCount), 1.0f,
            static_cast<float>(ScatterCountLimit)));
        settings.sizeJitter = ReadFloat(json, "sizeJitter", settings.sizeJitter, 0.0f, 0.9f);
        settings.streaksEnabled = ReadBool(json, "streaksEnabled", settings.streaksEnabled);
        settings.streaksAlongStroke = ReadBool(json, "streaksAlongStroke", settings.streaksAlongStroke);
        settings.smoothingEnabled = ReadBool(json, "smoothingEnabled", settings.smoothingEnabled);
        settings.smoothing = ReadFloat(json, "smoothing", settings.smoothing, 0.0f, 0.95f);
        settings.buildUp = ReadBool(json, "buildUp", settings.buildUp);
        const auto tipTexture = json.find("tipTexture");
        settings.tipTexture = tipTexture != json.end() && tipTexture->is_string() ? tipTexture->get<std::string>() : std::string();
        settings.tipChannel = static_cast<TipChannel>(static_cast<int>(ReadFloat(json, "tipChannel", 0.0f, 0.0f,
            static_cast<float>(TipChannel::Luminance))));
        settings.tipInvert = ReadBool(json, "tipInvert", settings.tipInvert);
        settings.eraseFlow = ReadFloat(json, "eraseFlow", settings.eraseFlow, 0.01f, 1.0f);
        return settings;
    }

    std::vector<Preset> ParsePresets(std::string_view text, std::string& error)
    {
        std::vector<Preset> presets;
        const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);

        if(document.is_discarded() || !document.is_object() || !document.contains("presets") ||
            !document.at("presets").is_array())
        {
            error = "not a brush presets file";
            return presets;
        }

        for(const nlohmann::json& entry : document.at("presets"))
        {
            if(entry.is_object() && entry.contains("name") && entry.at("name").is_string())
            {
                presets.push_back({entry.at("name").get<std::string>(), FromJson(entry.value("settings", nlohmann::json::object())),
                    entry.value("client", nlohmann::json::object()), false});
            }
        }

        return presets;
    }

    std::string SerializePresets(const std::vector<Preset>& presets)
    {
        nlohmann::json list = nlohmann::json::array();

        for(const Preset& preset : presets)
        {
            if(!preset.builtIn)
            {
                list.push_back({{"name", preset.name}, {"settings", ToJson(preset.settings)}, {"client", preset.client}});
            }
        }

        return nlohmann::json{{"presets", list}}.dump(4);
    }

    float StepRadius(float radius, float notches)
    {
        return std::clamp(radius * std::pow(RadiusStepPerNotch, notches), MinimumRadius, MaximumRadius);
    }

    SurfaceFrame FrameOf(const Vector3& normal)
    {
        const Vector3 reference = std::abs(normal.y) < 0.9f ? Vector3{0.0f, 1.0f, 0.0f} : Vector3{0.0f, 0.0f, 1.0f};
        const Vector3 tangent = Vector3::Cross(reference, normal).Normalized();
        return SurfaceFrame{tangent, Vector3::Cross(normal, tangent)};
    }

    TipAxes TipAxesOn(const Settings& settings, const Vector3& normal)
    {
        const SurfaceFrame frame = FrameOf(normal);
        const Vector3 axis = TipAxis(settings, frame);
        const float shortRadius = settings.radius * std::clamp(settings.roundness, 0.1f, 1.0f);
        return TipAxes{axis * settings.radius, Vector3::Cross(normal, axis).Normalized() * shortRadius};
    }

    std::optional<Vector3> StreakDirection(const Vector3& normal, const std::optional<Vector3>& strokeDirection)
    {
        const Vector3 wanted = strokeDirection ? *strokeDirection : Vector3{0.0f, -1.0f, 0.0f};
        const Vector3 inPlane = wanted - normal * Vector3::Dot(wanted, normal);

        // Down on a floor (or a stroke straight into the surface): no direction along it.
        if(wanted.Length() <= 0.0f || inPlane.Length() < 0.25f * wanted.Length())
        {
            return std::nullopt;
        }

        return inPlane.Normalized();
    }

    bool DabDue(const Settings& settings, const std::optional<Vector3>& lastDab, const Vector3& point)
    {
        if(!lastDab)
        {
            return true;
        }

        const float moved = (point - *lastDab).Length();
        return settings.spacingEnabled ? moved >= settings.radius * settings.spacing : moved > 0.0f;
    }

    std::vector<Sample> MakeDab(const Settings& settings, const Vector3& point, const Vector3& normal,
        const std::optional<Vector3>& strokeDirection, std::uint32_t seed, const TipImage* tip, float minimumRadius)
    {
        const float minimum = std::clamp(minimumRadius, MinimumRadius, MaximumRadius);
        std::uint32_t state = seed * 2654435761u + 0x9E3779B9u;
        state = state == 0u ? 1u : state;
        const SurfaceFrame frame = FrameOf(normal);
        const Vector3 axis = TipAxis(settings, frame);
        const bool waitForStroke = settings.streaksAlongStroke && !strokeDirection;
        const std::optional<Vector3> streakDirection = settings.streaksEnabled && !waitForStroke && tip == nullptr ?
            StreakDirection(normal, settings.streaksAlongStroke ? strokeDirection : std::nullopt) : std::nullopt;
        const int copies = settings.scatterEnabled ? std::clamp(settings.scatterCount, 1, ScatterCountLimit) : 1;
        std::vector<Sample> samples;

        for(int copy = 0; copy < copies; ++copy)
        {
            // Stage 1: where this copy lands and how big it is (scattering); else the cursor and the full tip.
            Vector3 centre = point;
            float radius = settings.radius;

            if(settings.scatterEnabled)
            {
                const float angle = 2.0f * std::numbers::pi_v<float> * NextRandom(state);
                const float distance = settings.radius * settings.scatter * std::sqrt(NextRandom(state));
                centre = point + (frame.tangent * std::cos(angle) + frame.bitangent * std::sin(angle)) * distance;
                radius = (std::max)(minimum, settings.radius *
                    (1.0f - std::clamp(settings.sizeJitter, 0.0f, 0.9f) * NextRandom(state)));
            }

            // Stage 2: streaks from it, the tip image, or the round tip.
            if(streakDirection)
            {
                AppendStreaks(samples, settings, centre, normal, *streakDirection, radius, state, minimum);
            }
            else if(tip != nullptr)
            {
                AppendImageTip(samples, settings, centre, frame, normal, radius, *tip, minimum);
            }
            else
            {
                AppendTip(samples, settings, centre, axis, radius, minimum);
            }
        }

        return samples;
    }

    PreviewImage PreviewStroke(const Settings& settings, int width, int height, float cellsPerRadius, const TipImage* tip)
    {
        PreviewImage image = EmptyImage(width, height);
        const float cellsPerMetre = cellsPerRadius / (std::max)(settings.radius, MinimumRadius);
        const float metresWide = static_cast<float>(image.width) / cellsPerMetre;
        const float metresHigh = static_cast<float>(image.height) / cellsPerMetre;
        // A wave across the image; streaks run down from the stroke, so it sits higher with them.
        const float middle = settings.streaksEnabled && tip == nullptr ? 0.3f : 0.5f;
        const float step = (std::max)(settings.spacingEnabled ? settings.spacing * settings.radius : settings.radius * 0.1f,
            1.0e-3f);
        const float start = settings.radius;
        const float end = (std::max)(start, metresWide - settings.radius);
        std::optional<Vector3> previous;
        std::uint32_t seed = 0;

        for(float x = start; x <= end; x += step)
        {
            const float phase = (x - start) / (std::max)(end - start, 1.0e-3f);
            const float y = metresHigh * middle - metresHigh * 0.18f * std::sin(phase * 2.0f * std::numbers::pi_v<float>);
            const Vector3 point{x, -y, 0.0f};
            const std::optional<Vector3> direction = previous ? std::optional<Vector3>(point - *previous) : std::nullopt;

            for(const Sample& sample : MakeDab(settings, point, Vector3{0.0f, 0.0f, 1.0f}, direction, seed++, tip))
            {
                RasterizeSample(image, sample, cellsPerMetre, settings.buildUp);
            }

            previous = point;
        }

        return image;
    }

    PreviewImage PreviewDab(const Settings& settings, int width, int height, float cellsPerRadius, const TipImage* tip)
    {
        PreviewImage image = EmptyImage(width, height);
        const float cellsPerMetre = cellsPerRadius / (std::max)(settings.radius, MinimumRadius);
        const float centreY = static_cast<float>(image.height) * (settings.streaksEnabled && tip == nullptr ? 0.3f : 0.5f) /
            cellsPerMetre;
        const Vector3 point{static_cast<float>(image.width) * 0.5f / cellsPerMetre, -centreY, 0.0f};

        for(const Sample& sample : MakeDab(settings, point, Vector3{0.0f, 0.0f, 1.0f}, std::nullopt, 1u, tip))
        {
            RasterizeSample(image, sample, cellsPerMetre, settings.buildUp);
        }

        return image;
    }
}
