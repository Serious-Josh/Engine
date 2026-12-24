#include "Editor/AccumulationBrushShapes.h"

#include <algorithm>

namespace AccumulationBrushShapes
{
    nlohmann::json ToJson(const Target& target)
    {
        return nlohmann::json{
            {"channelAmounts", target.channelAmounts},
            {"erase", target.erase},
            {"eraseAllChannels", target.eraseAllChannels},
            {"objectLock", target.objectLock},
            {"storeIn", target.storage == Storage::Canvas ? "canvas" : (target.storage == Storage::Volume ? "volume" : "auto")}};
    }

    Target TargetFromJson(const nlohmann::json& json)
    {
        Target target;

        if(!json.is_object())
        {
            return target;
        }

        const auto amounts = json.find("channelAmounts");

        if(amounts != json.end() && amounts->is_array() && amounts->size() == Accumulation::ChannelCount)
        {
            for(std::size_t channel = 0; channel < Accumulation::ChannelCount; ++channel)
            {
                const nlohmann::json& amount = (*amounts)[channel];
                target.channelAmounts[channel] = amount.is_number() ? std::clamp(amount.get<float>(), 0.0f, 1.0f) : 0.0f;
            }
        }

        target.erase = json.value("erase", target.erase);
        target.eraseAllChannels = json.value("eraseAllChannels", target.eraseAllChannels);
        target.objectLock = json.value("objectLock", target.objectLock);
        const auto storage = json.find("storeIn");

        if(storage != json.end() && storage->is_string())
        {
            const std::string value = storage->get<std::string>();
            target.storage = value == "canvas" ? Storage::Canvas : (value == "volume" ? Storage::Volume : Storage::Auto);
        }

        return target;
    }

    std::vector<Accumulation::Splat> ToSplats(std::span<const Brush::Sample> samples, const Target& target, bool buildUp)
    {
        std::vector<Accumulation::Splat> splats;
        splats.reserve(samples.size());

        for(const Brush::Sample& sample : samples)
        {
            Accumulation::Splat splat;
            splat.position = {sample.position.x, sample.position.y, sample.position.z};
            splat.radius = std::clamp(sample.radius, Accumulation::VoxelSize, Accumulation::MaximumSplatRadius);
            splat.hardness = static_cast<std::uint8_t>(std::clamp(sample.hardness, 0.0f, 0.95f) * 255.0f);
            splat.mode = target.erase ? Accumulation::SplatMode::Erase :
                (buildUp ? Accumulation::SplatMode::Add : Accumulation::SplatMode::Max);
            const float full = std::clamp(sample.weight, 0.0f, 1.0f) * DabAmountAtFullWeight;

            for(std::size_t channel = 0; channel < Accumulation::ChannelCount; ++channel)
            {
                const float share = target.erase && target.eraseAllChannels ? 1.0f :
                    std::clamp(target.channelAmounts[channel], 0.0f, 1.0f);
                splat.amounts[channel] = share > 0.0f ? static_cast<std::uint8_t>(std::clamp(full * share, 1.0f, 255.0f)) : 0u;
            }

            splats.push_back(splat);
        }

        return splats;
    }

    bool StrokeUsesCanvas(const Target& target, float radius)
    {
        return target.storage == Storage::Canvas ||
            (target.storage == Storage::Auto && radius < Accumulation::CanvasRoutingRadius);
    }

    float MinimumSampleRadius(bool canvas)
    {
        return canvas ? Accumulation::CanvasMinimumRadius : Accumulation::VoxelSize;
    }

    std::vector<Accumulation::CanvasDab> ToCanvasDabs(std::span<const Brush::Sample> samples, const Target& target, bool buildUp,
        const Vector3& point, const Vector3& normal)
    {
        std::vector<Accumulation::CanvasDab> dabs;
        dabs.reserve(samples.size());

        for(const Brush::Sample& sample : samples)
        {
            Accumulation::CanvasDab dab;
            dab.splat.position = {sample.position.x, sample.position.y, sample.position.z};
            dab.splat.radius = std::clamp(sample.radius, Accumulation::CanvasMinimumRadius, Accumulation::MaximumSplatRadius);
            dab.splat.hardness = static_cast<std::uint8_t>(std::clamp(sample.hardness, 0.0f, 0.95f) * 255.0f);
            dab.splat.mode = target.erase ? Accumulation::SplatMode::Erase :
                (buildUp ? Accumulation::SplatMode::Add : Accumulation::SplatMode::Max);
            const float full = std::clamp(sample.weight, 0.0f, 1.0f) * DabAmountAtFullWeight;

            // Grime, soot, dust and wetness (snow and ice stay in the volume: ToVolumeOnlySplats).
            for(std::size_t channel = 0; channel < 4; ++channel)
            {
                const float share = target.erase && target.eraseAllChannels ? 1.0f :
                    std::clamp(target.channelAmounts[channel], 0.0f, 1.0f);
                dab.splat.amounts[channel] = share > 0.0f ? static_cast<std::uint8_t>(std::clamp(full * share, 1.0f, 255.0f)) :
                    0u;
            }

            dab.point = {point.x, point.y, point.z};
            dab.normal = {normal.x, normal.y, normal.z};
            dabs.push_back(dab);
        }

        return dabs;
    }

    std::vector<Accumulation::Splat> ToVolumeOnlySplats(std::span<const Brush::Sample> samples, const Target& target,
        bool buildUp)
    {
        if(target.erase || (target.channelAmounts[4] <= 0.0f && target.channelAmounts[5] <= 0.0f))
        {
            return {};
        }

        Target frozenOnly = target;

        for(std::size_t channel = 0; channel < 4; ++channel)
        {
            frozenOnly.channelAmounts[channel] = 0.0f;
        }

        return ToSplats(samples, frozenOnly, buildUp);
    }
}
