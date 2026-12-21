#include "Scene/DecalComponent.h"

#include "assets/AssetID.h"

#include <cmath>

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

    bool InRange(float value, float minimum, float maximum)
    {
        return std::isfinite(value) && value >= minimum && value <= maximum;
    }
}

bool ValidateDecal(const DecalComponent& decal, std::string* error)
{
    if(!decal.material.empty() && !AssetID::ParseReference(decal.material))
    {
        return Fail(error, "The decal material must be an asset:<uuid> reference.");
    }

    if(decal.receiverMask > 0xFFu)
    {
        return Fail(error, "The receiver mask has 8 groups.");
    }

    if(!InRange(decal.angleFadeStartDegrees, 0.0f, DecalComponent::MaximumAngleDegrees) ||
        !InRange(decal.angleFadeEndDegrees, 0.0f, DecalComponent::MaximumAngleDegrees) ||
        decal.angleFadeEndDegrees < decal.angleFadeStartDegrees)
    {
        return Fail(error, "The angle fade must run from a start to an end angle between 0 and 90 degrees.");
    }

    if(!InRange(decal.depthFade, 0.0f, 0.5f))
    {
        return Fail(error, "The depth fade must be between 0 and 0.5.");
    }

    if(!InRange(decal.opacity, 0.0f, 1.0f))
    {
        return Fail(error, "The opacity must be between 0 and 1.");
    }

    return true;
}
