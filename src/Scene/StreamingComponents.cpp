#include "Scene/StreamingComponents.h"

#include "assets/AssetID.h"

#include <algorithm>
#include <unordered_set>

namespace
{
bool Fail(std::string* error, const char* message)
{
    if(error)
    {
        *error = message;
    }

    return false;
}
}

bool ValidateStreamingSource(const StreamingSourceComponent& source, std::string* error)
{
    if(!std::isfinite(source.distanceScale) || source.distanceScale <= 0.0f ||
        source.distanceScale > StreamingSourceComponent::MaximumDistanceScale)
    {
        return Fail(error, "Distance scale must be above 0 and at most 100.");
    }

    if(!std::isfinite(source.predictSeconds) || source.predictSeconds < 0.0f ||
        source.predictSeconds > StreamingSourceComponent::MaximumPredictSeconds)
    {
        return Fail(error, "Look-ahead must be between 0 and 60 seconds.");
    }

    return true;
}

bool ValidateSaveState(const SaveStateComponent& state, std::string* error)
{
    return state.policy <= SaveStateComponent::Policy::Reset || Fail(error, "The policy must be Save, Session or Reset.");
}

bool StreamingCrossingComponent::Names(std::string_view level) const
{
    return std::ranges::find(load, level) != load.end() || std::ranges::find(unload, level) != unload.end();
}

bool ValidateStreamingCrossing(const StreamingCrossingComponent& crossing, std::string* error)
{
    for(const float size : crossing.size)
    {
        if(!std::isfinite(size) || size <= 0.0f || size > StreamingCrossingComponent::MaximumSize)
        {
            return Fail(error, "Crossing sizes must be above 0 and at most 10000 m.");
        }
    }

    if(crossing.wanted != StreamingCrossingComponent::Wanted::Loaded && crossing.wanted != StreamingCrossingComponent::Wanted::Active)
    {
        return Fail(error, "A crossing's levels must become Loaded or Active.");
    }

    std::unordered_set<std::string_view> named;

    for(const std::vector<std::string>* list : {&crossing.load, &crossing.unload})
    {
        for(const std::string& level : *list)
        {
            if(!AssetID::Parse(level))
            {
                return Fail(error, "A crossing's levels must be asset IDs.");
            }

            if(!named.insert(level).second)
            {
                return Fail(error, "A crossing can name a level only once, in Load or in Unload.");
            }
        }
    }

    return true;
}
