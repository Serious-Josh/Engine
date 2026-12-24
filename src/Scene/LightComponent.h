#pragma once

#include "Math/Vector3.h"
#include "Math/Math.h"
#include "Renderer/ColorPurity.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <string>

// Persisted as u32 (cooked) and as a name (loose); keep values stable.
enum class LightType : std::uint32_t
{
    Point = 0,
    Spot = 1,
    Directional = 2,
    // Area lights (2026-12-23, decisions AL1-AL8): a planar emitter (LightComponent::areaShape) facing local +Z.
    Area = 3
};

// Area lights AL1: the emitting shape of an Area Light. Persisted as u32 and as a name; keep values stable.
enum class AreaLightShape : std::uint32_t
{
    Rectangle = 0,
    Disk = 1
};

inline const char* AreaLightShapeName(AreaLightShape shape)
{
    switch(shape)
    {
    case AreaLightShape::Rectangle:
        return "Rectangle";

    case AreaLightShape::Disk:
        return "Disk";

    default:
        return nullptr;
    }
}

// Area lights AL5: the four barn door flaps of a Rectangle, by the panel edge they hinge on (local axes of the Light).
enum AreaLightFlap : std::uint32_t
{
    AreaLightFlapRight = 0,  // The +X edge.
    AreaLightFlapLeft = 1,   // The -X edge.
    AreaLightFlapTop = 2,    // The +Y edge.
    AreaLightFlapBottom = 3, // The -Y edge.
    AreaLightFlapCount = 4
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

    case LightType::Area:
        return "Area";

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
// - Area (area lights, 2026-12-23): a planar panel centred on the Light, emitting along local +Z (back side black unless
//   areaTwoSided). Its size comes from these fields, never from the transform's scale (AL8): areaWidth (local X) and
//   areaHeight (local Y) for a Rectangle, areaDiameter for a Disk. intensity is the panel's luminous flux in lumens (AL3);
//   resizing keeps the flux, so the panel's luminance is flux / (pi * area * sides) nits (two-sided panels split the flux
//   over both faces). range and rangeAttenuation work as for Point/Spot. areaSpread (radians, full angle, pi = no effect)
//   narrows emission like a softbox grid (Blender's spread model), normalized so the flux is unchanged. barnDoorAngles
//   (radians from the panel normal, pi/2 = no effect) and barnDoorLengths (m, 0 = no effect) are four opaque flaps on a
//   Rectangle's edges (AreaLightFlap order); they block light, so they lower the emitted flux. areaSourceTexture is a
//   project-relative HDR or LDR image over the panel (AL6), normalized by its average luminance so the flux is unchanged.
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
    static constexpr float MinimumAreaSize = 0.001f;
    static constexpr float MaximumAreaSize = 100.0f;
    static constexpr float MinimumAreaSpread = 0.01745329252f; // 1 degree.
    static constexpr float MaximumAreaSpread = 3.14159265359f; // 180 degrees: no effect.
    static constexpr float MaximumBarnDoorAngle = 1.57079632679f; // 90 degrees: no effect.
    static constexpr float MaximumBarnDoorLength = 10.0f;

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
    // Area lights (Area only; every field is kept for every type). Written only when not the default, so scenes without Area
    // Lights stay byte-identical.
    AreaLightShape areaShape = AreaLightShape::Rectangle;
    float areaWidth = 1.0f;
    float areaHeight = 0.5f;
    float areaDiameter = 0.5f;
    bool areaTwoSided = false;
    float areaSpread = MaximumAreaSpread;
    std::array<float, AreaLightFlapCount> barnDoorAngles{
        MaximumBarnDoorAngle, MaximumBarnDoorAngle, MaximumBarnDoorAngle, MaximumBarnDoorAngle};
    std::array<float, AreaLightFlapCount> barnDoorLengths{0.2f, 0.2f, 0.2f, 0.2f};
    std::string areaSourceTexture;

    bool operator==(const LightComponent& other) const
    {
        return enabled == other.enabled && type == other.type && colorInput == other.colorInput && color.x == other.color.x &&
            color.y == other.color.y && color.z == other.color.z && intensity == other.intensity &&
            angularRadius == other.angularRadius && sourceRadius == other.sourceRadius &&
            affectsAtmosphere == other.affectsAtmosphere && range == other.range &&
            rangeAttenuation == other.rangeAttenuation &&
            innerConeAngle == other.innerConeAngle &&
            outerConeAngle == other.outerConeAngle && areaShape == other.areaShape && areaWidth == other.areaWidth &&
            areaHeight == other.areaHeight && areaDiameter == other.areaDiameter && areaTwoSided == other.areaTwoSided &&
            areaSpread == other.areaSpread && barnDoorAngles == other.barnDoorAngles &&
            barnDoorLengths == other.barnDoorLengths && areaSourceTexture == other.areaSourceTexture;
    }

    // Area lights: the emitting area of one face (m^2).
    float AreaFaceArea() const
    {
        return areaShape == AreaLightShape::Disk ? 0.785398163397f * areaDiameter * areaDiameter : areaWidth * areaHeight;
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
    else if(type == LightType::Area)
    {
        // A 1 m x 0.5 m studio softbox panel.
        light.intensity = 4000.0f;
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
        std::isfinite(light.sourceRadius) && std::isfinite(light.areaWidth) && std::isfinite(light.areaHeight) &&
        std::isfinite(light.areaDiameter) && std::isfinite(light.areaSpread);
    bool barnDoorsValid = true;

    for(std::uint32_t flap = 0; flap < AreaLightFlapCount; ++flap)
    {
        const float angle = light.barnDoorAngles[flap];
        const float length = light.barnDoorLengths[flap];
        barnDoorsValid = barnDoorsValid && std::isfinite(angle) && std::isfinite(length) && angle >= 0.0f &&
            angle <= LightComponent::MaximumBarnDoorAngle && length >= 0.0f && length <= LightComponent::MaximumBarnDoorLength;
    }

    const auto validAreaSize = [](float size)
    {
        return size >= LightComponent::MinimumAreaSize && size <= LightComponent::MaximumAreaSize;
    };
    const char* reason = nullptr;

    if(!LightTypeName(light.type))
    {
        reason = "Light type must be Point, Spot, Directional or Area.";
    }
    else if(!AreaLightShapeName(light.areaShape))
    {
        reason = "Area light shape must be Rectangle or Disk.";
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
    else if(!validAreaSize(light.areaWidth) || !validAreaSize(light.areaHeight) || !validAreaSize(light.areaDiameter))
    {
        reason = "Area light width, height and diameter must be between 0.001 and 100 meters.";
    }
    else if(light.areaSpread < LightComponent::MinimumAreaSpread || light.areaSpread > LightComponent::MaximumAreaSpread)
    {
        reason = "Area light spread must be between 1 and 180 degrees.";
    }
    else if(!barnDoorsValid)
    {
        reason = "Barn door angles must be between 0 and 90 degrees and lengths between 0 and 10 meters.";
    }

    if(reason && error)
    {
        *error = reason;
    }

    return reason == nullptr;
}
