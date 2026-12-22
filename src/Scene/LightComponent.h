#pragma once

#include "Math/Vector3.h"
#include "Math/Math.h"
#include "Renderer/ColorPurity.h"

#include <cmath>
#include <cstdint>
#include <string>

// Persisted as u32 (cooked) and as a name (loose); keep values stable.
enum class LightType : std::uint32_t
{
    Point = 0,
    Spot = 1,
    Directional = 2
};

inline const char* LightTypeName(LightType type)
{
    switch(type)
    {
    case LightType::Point:
        return "Point";

    case LightType::Spot:
        return "Spot";

    case LightType::Directional:
        return "Directional";

    default:
        return nullptr;
    }
}

// Authored light intent only. Position and direction come from the object's evaluated world
// transform (light travels along local +Z); no GPU resource, shadow map or runtime state is
// stored here. Every field is kept for every type, so switching type never discards values.
//
// Physical units (PhotometricUnits.h):
// - color: linear Rec.709 tint, channels in [0, 1]; the renderer normalizes it to unit luminance, so it never
//   changes brightness. A black tint emits nothing.
// - intensity, Point/Spot: luminous flux in lumens. Irradiance follows the inverse-square law (evaluated no
//   closer than 1 cm) inside range. Spot flux is normalized over its actual cone profile.
// - range (m), Point/Spot: the light's influence radius, also its culling bound; nothing is lit at or beyond it.
// - rangeAttenuation, Point/Spot: true fades illumination smoothly to zero approaching range
//   (saturate(1 - (d / range)^4)^2); false keeps the raw inverse-square law up to a hard cutoff at range.
//   Neither changes the light's flux definition.
// - intensity, Directional: illuminance in lux on a surface facing the light.
// - angularRadius (radians), Directional: the sun disk half-angle (shadow owner only).
// - sourceRadius (m), Point/Spot: the radius of the emitting sphere (light radius plan, 2026-12-02). The ray-traced lighting
//   modes sample a point on the sphere, which softens shadows and turns glossy highlights into discs; the flux and the light far
//   away are unchanged, and the near field is bounded instead of growing without limit. Lights are reached by light sampling
//   only (never hit by rays or seen in mirrors). 0 is a true point light. Scenes saved before the field read 2.5 cm.
// - affectsAtmosphere, Directional (physical sky S2, HDRP's "Affect Physically Based Sky"): with a physical sky, the sun owner's
//   intensity is its illuminance above the atmosphere; the atmosphere attenuates and tints it on the way down and it lights the
//   sky. Off keeps the authored illuminance at the ground and the light does not light the sky. No effect without a physical sky.
// - innerConeAngle/outerConeAngle (radians), Spot: half-angles from the +Z axis.
struct LightComponent
{
    static constexpr float MaximumColorChannel = 1.0f;
    // Upper bound for intensity of every type, far above any real source (a stadium floodlight is ~10^6 lm;
    // direct sunlight ~1.2 * 10^5 lx), so a type switch never invalidates a value.
    static constexpr float MaximumIntensity = 1.0e10f;
    static constexpr float MinimumRange = 0.01f;
    static constexpr float MaximumRange = 10000.0f;
    static constexpr float MinimumOuterConeAngle = 0.01745329252f; // 1 degree.
    static constexpr float MaximumOuterConeAngle = 1.55334303427f; // 89 degrees.
    static constexpr float MaximumSourceRadius = 10.0f;

    bool enabled = true;
    LightType type = LightType::Point;
    Vector3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1000.0f; // Lumens: roughly a 75 W incandescent bulb.
    float angularRadius = ToRadians(0.27f);
    float sourceRadius = 0.025f; // A household bulb.
    bool affectsAtmosphere = true;
    float range = 10.0f;
    bool rangeAttenuation = true;
    float innerConeAngle = 0.34906585040f; // 20 degrees.
    float outerConeAngle = 0.52359877560f; // 30 degrees.
    // Working color space CS10/CS10c: how color is read (sRGB, Display P3, Rec.2020, Kelvin, Wavelength) and its purity.
    // The default (sRGB, purity 0) is not written, so older scenes are unchanged.
    ColorInput colorInput;

    bool operator==(const LightComponent& other) const
    {
        return enabled == other.enabled && type == other.type && colorInput == other.colorInput && color.x == other.color.x &&
            color.y == other.color.y && color.z == other.color.z && intensity == other.intensity &&
            angularRadius == other.angularRadius && sourceRadius == other.sourceRadius &&
            affectsAtmosphere == other.affectsAtmosphere && range == other.range &&
            rangeAttenuation == other.rangeAttenuation &&
            innerConeAngle == other.innerConeAngle &&
            outerConeAngle == other.outerConeAngle;
    }

    bool operator!=(const LightComponent& other) const
    {
        return !(*this == other);
    }
};

// Defaults used by Hierarchy creation for each type. Add Component uses LightComponent{} (Point).
inline LightComponent DefaultLightComponent(LightType type)
{
    LightComponent light;
    light.type = type;

    if(type == LightType::Directional)
    {
        // Lux: bright overcast daylight, which a mid-grey surface meters near the default reference exposure.
        light.intensity = 2000.0f;
    }

    return light;
}

// Shared by authoring, both codecs and future checked gameplay APIs. Every field is validated
// regardless of type so a later type switch is always valid. Values are never clamped.
inline bool ValidateLightComponent(const LightComponent& light, std::string* error = nullptr)
{
    if(error)
    {
        error->clear();
    }

    const bool finite = std::isfinite(light.color.x) && std::isfinite(light.color.y) &&
        std::isfinite(light.color.z) && std::isfinite(light.intensity) && std::isfinite(light.range) &&
        std::isfinite(light.innerConeAngle) && std::isfinite(light.outerConeAngle) && std::isfinite(light.angularRadius) &&
        std::isfinite(light.sourceRadius);
    const char* reason = nullptr;

    if(!LightTypeName(light.type))
    {
        reason = "Light type must be Point, Spot or Directional.";
    }
    else if(!finite)
    {
        reason = "Light color, intensity, range and angles must be finite.";
    }
    else if((light.color.x < 0.0f || light.color.y < 0.0f || light.color.z < 0.0f ||
        light.color.x > LightComponent::MaximumColorChannel || light.color.y > LightComponent::MaximumColorChannel ||
        light.color.z > LightComponent::MaximumColorChannel))
    {
        reason = "Light color channels must be between 0 and 1 (use intensity for brightness).";
    }
    else if(!ColorSpace::ValidColorInput(light.colorInput))
    {
        reason = "Light color input must be a known mode with purity 0-1, 1000-40000 K and 380-700 nm.";
    }
    else if(light.intensity < 0.0f || light.intensity > LightComponent::MaximumIntensity)
    {
        reason = "Light intensity (lumens, or lux for Directional) must be between 0 and 10^10.";
    }
    else if(light.angularRadius < 0.0f)
    {
        reason = "Angular radius must be nonnegative.";
    }
    else if(light.sourceRadius < 0.0f || light.sourceRadius > LightComponent::MaximumSourceRadius)
    {
        reason = "Light source radius must be between 0 and 10 meters.";
    }
    else if(light.range < LightComponent::MinimumRange || light.range > LightComponent::MaximumRange)
    {
        reason = "Light range must be between 0.01 and 10000 meters.";
    }
    else if(light.outerConeAngle < LightComponent::MinimumOuterConeAngle ||
        light.outerConeAngle > LightComponent::MaximumOuterConeAngle)
    {
        reason = "Spot outer cone angle must be between 1 and 89 degrees.";
    }
    else if(light.innerConeAngle < 0.0f || light.innerConeAngle > light.outerConeAngle)
    {
        reason = "Spot inner cone angle must be between 0 degrees and the outer cone angle.";
    }

    if(reason && error)
    {
        *error = reason;
    }

    return reason == nullptr;
}
