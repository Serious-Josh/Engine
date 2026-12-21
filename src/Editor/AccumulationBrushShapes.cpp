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
            {"objectLock", target.objectLock}};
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
}
