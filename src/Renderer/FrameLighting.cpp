#include "Renderer/FrameLighting.h"
#include "Renderer/ColorSpace.h"

#include "Renderer/SkyAtmosphereModel.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace
{
    bool IsFinite(const Vector3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    bool Fail(std::string* error, const char* message)
    {
        if(error)
        {
            *error = message;
        }

        return false;
    }

    // Area lights: the area of one face of a resolved Area Light (m^2).
    float AreaFaceArea(const ResolvedSceneLight& light)
    {
        return light.areaShape == AreaLightShape::Disk ? 0.785398163397f * light.areaDiameter * light.areaDiameter :
            light.areaWidth * light.areaHeight;
    }

    // Packs one resolved Light into GPU render units (PhotometricUnits.h): the unit-luminance tint times the luminous
    // intensity (Point: flux / 4 pi; Spot: flux over its emission solid angle) or illuminance (Directional), times
    // the scene pre-scale. Computed in double; the GPU applies it once.
    // workingColor: light.color is already a working-space color (the moon through the atmosphere), not an authored tint.
    bool PackLight(const ResolvedSceneLight& light, double renderScale, GPULight& record, bool workingColor = false)
    {
        double photometric = light.intensity;

        if(light.type == LightType::Point)
        {
            photometric = Photometry::PointIntensity(light.intensity);
        }
        else if(light.type == LightType::Spot)
        {
            photometric = Photometry::SpotAxisIntensity(light.intensity, light.innerConeAngle, light.outerConeAngle);
        }
        else if(light.type == LightType::Area)
        {
            // Area lights: the panel's luminance (nits), so radiance is the panel's radiance in render units.
            photometric = Photometry::AreaLuminance(light.intensity, AreaFaceArea(light), light.areaTwoSided ? 2.0 : 1.0);
        }

        const Vector3 tint = workingColor ? Photometry::UnitLuminanceWorkingColor(light.color) :
            Photometry::UnitLuminanceColor(light.color, light.colorInput);
        const double scale = photometric * renderScale;
        const Vector3 radiance{float(tint.x * scale), float(tint.y * scale), float(tint.z * scale)};
        const float cosOuter = std::cos(light.outerConeAngle);
        const float cosInner = std::cos(light.innerConeAngle);
        const bool finite = IsFinite(light.position) && IsFinite(light.direction) && IsFinite(radiance) &&
            std::isfinite(light.range) && std::isfinite(cosOuter) && std::isfinite(cosInner);

        if(!finite || !(light.direction.Length() > 0.5f))
        {
            return false;
        }

        record = {};
        record.position[0] = light.position.x;
        record.position[1] = light.position.y;
        record.position[2] = light.position.z;
        record.type = static_cast<std::uint32_t>(light.type);
        record.direction[0] = light.direction.x;
        record.direction[1] = light.direction.y;
        record.direction[2] = light.direction.z;
        // The sign carries the attenuation mode (positive: fade to zero at range; negative: hard cutoff at -range).
        record.range = light.rangeAttenuation ? light.range : -light.range;
        record.radiance[0] = radiance.x;
        record.radiance[1] = radiance.y;
        record.radiance[2] = radiance.z;
        record.cosOuterCone = cosOuter;
        record.cosInnerCone = cosInner;
        // Light radius plan: the emitting sphere's radius (padding[1]; GPULight::padding[0] is the moon flag of Directionals).
        // ENGINE_LIGHT_SOURCE_RADIUS=<m> (test switch) overrides every Point and Spot light's radius (0: point lights).
        static const float radiusOverride = []
        {
            const char* value = std::getenv("ENGINE_LIGHT_SOURCE_RADIUS");
            return value && *value ? static_cast<float>(std::atof(value)) : -1.0f;
        }();
        record.padding[1] = light.type == LightType::Directional ? 0.0f :
            radiusOverride >= 0.0f ? radiusOverride : light.sourceRadius;

        // Area lights: the record's own layout (ShaderData.h GPULightTypeArea); padding[2] (the area index) is set by the caller.
        if(light.type == LightType::Area)
        {
            if(!IsFinite(light.tangent) || !(light.tangent.Length() > 0.5f))
            {
                return false;
            }

            record.type = GPULightTypeArea;
            record.cosOuterCone = float(Photometry::AreaSpreadTangent(light.areaSpread));
            record.cosInnerCone = AreaFaceArea(light);
            record.padding[0] = light.areaTwoSided ? 2.0f : 1.0f;
            // The panel's bounding radius (half its diagonal; a Disk's radius), for culling and point-free weights.
            record.padding[1] = light.areaShape == AreaLightShape::Disk ? 0.5f * light.areaDiameter :
                0.5f * std::sqrt(light.areaWidth * light.areaWidth + light.areaHeight * light.areaHeight);
            record.padding[2] = 0.0f;
        }

        return true;
    }

    // Area lights: the values of an Area record's extension (the renderer resolves the texture; ShaderData.h SceneAreaLight).
    SceneAreaLight ResolveAreaLight(const ResolvedSceneLight& light, const GPULight& record)
    {
        SceneAreaLight area;
        const Vector3 normal = light.direction.Normalized();
        // Re-orthogonalized against the normal, so the frame is exact whatever the rounding of the two axes.
        Vector3 tangent = light.tangent - normal * Vector3::Dot(light.tangent, normal);
        tangent = tangent.Length() > 1.0e-6f ? tangent.Normalized() : Vector3{1.0f, 0.0f, 0.0f};
        const bool disk = light.areaShape == AreaLightShape::Disk;

        for(int axis = 0; axis < 3; ++axis)
        {
            area.centre[axis] = record.position[axis];
            area.normal[axis] = (&normal.x)[axis];
            area.tangent[axis] = (&tangent.x)[axis];
            area.emission[axis] = record.radiance[axis];
        }

        area.disk = disk;
        area.halfWidth = 0.5f * (disk ? light.areaDiameter : light.areaWidth);
        area.halfHeight = 0.5f * (disk ? light.areaDiameter : light.areaHeight);
        area.twoSided = light.areaTwoSided;
        area.tanHalfSpread = float(Photometry::AreaSpreadTangent(light.areaSpread));
        area.spreadNormalization = float(Photometry::AreaSpreadNormalization(light.areaSpread));
        area.faceArea = AreaFaceArea(light);
        area.signedRange = record.range;

        for(std::uint32_t flap = 0; flap < AreaLightFlapCount; ++flap)
        {
            area.barnDoorAngles[flap] = light.barnDoorAngles[flap];
            // Barn doors are a Rectangle's only.
            area.barnDoorLengths[flap] = disk ? 0.0f : light.barnDoorLengths[flap];
        }

        area.sourceTexture = light.areaSourceTexture;
        return area;
    }

    // A sun in GPU render units: unit-luminance tint, pre-scaled illuminance.
    bool ConvertSun(DirectionalLight& sun, double renderScale)
    {
        if(!IsFinite(sun.direction) || !IsFinite(sun.color) || !std::isfinite(sun.intensity) || sun.intensity < 0.0f ||
            !std::isfinite(sun.angularRadius) || sun.angularRadius < 0.0f)
        {
            return false;
        }

        sun.color = Photometry::UnitLuminanceColor(sun.color, sun.colorInput);
        sun.intensity = float(double(sun.intensity) * renderScale);
        return std::isfinite(sun.intensity);
    }
}

bool BuildFrameLighting(const DirectionalLight& legacySun, const SceneLightingSnapshot* snapshot,
    FrameLighting& lighting, std::string* error, const SceneLightingSettings* proceduralSettings, const SunAtmosphere* atmosphere)
{
    FrameLighting candidate;
    candidate.sun = legacySun;
    candidate.table.lightCount = 0;
    const SceneLightingSettings settings = snapshot ? snapshot->lightingSettings :
        (proceduralSettings ? *proceduralSettings : SceneLightingSettings{});

    if(!ValidateSceneLightingSettings(settings))
    {
        return Fail(error, "Scene photometric calibration must be finite and in range.");
    }

    const double renderScale = Photometry::RenderScale(settings.referenceEV100);

    // Physical sky S1: the converted sun is also the light above the atmosphere (S1 does not attenuate it).
    const auto setAtmosphereSun = [&]()
    {
        candidate.atmosphereSun.direction = candidate.sun.direction;
        candidate.atmosphereSun.irradiance = candidate.sun.color * candidate.sun.intensity;
        candidate.atmosphereSun.referenceEV100 = settings.referenceEV100;
    };

    if(!snapshot)
    {
        if(!ConvertSun(candidate.sun, renderScale))
        {
            return Fail(error, "The procedural sun is not finite.");
        }

        setAtmosphereSun();
        lighting = candidate;
        return true;
    }

    // Many-light M2: the table grows with the scene. The only bound is the 32-bit light index shaders use.
    if(snapshot->additionalLights.size() > UINT32_MAX)
    {
        return Fail(error, "Scene lighting exceeds 32-bit light indexing.");
    }

    // Captured file scenes are authoritative even when empty. Only explicit procedural-demo
    // callers may opt into their compatibility source; file Scene storage is already discarded.
    if(snapshot->suppressLegacyDirectional)
    {
        // A captured scene never uses the procedural-demo compatibility source.
        candidate.sun.angularRadius = 0.0f;
        candidate.sun.color = {0.0f, 0.0f, 0.0f};
        candidate.sun.intensity = 0.0f;
        candidate.sun.direction = {0.0f, -1.0f, 0.0f};

        if(snapshot->sunDirectional)
        {
            const ResolvedSceneLight& owner = *snapshot->sunDirectional;
            candidate.sun.direction = owner.direction;
            candidate.sun.color = owner.color;
            candidate.sun.colorInput = owner.colorInput;
            candidate.sun.intensity = owner.intensity;
            candidate.sun.angularRadius = owner.angularRadius;
            candidate.sunObjectID = owner.objectID;
            candidate.sunCelestial = owner.celestial;
        }
    }

    if(!ConvertSun(candidate.sun, renderScale))
    {
        return Fail(error, "The shadow-owner Directional Light is not finite.");
    }

    setAtmosphereSun();

    // Physical sky S2 (§4.3): the owner's intensity is its illuminance above the atmosphere. The ground-level sun is that light
    // times the transmittance toward the sun (zero below the horizon), renormalized to a unit-luminance tint. An owner that does
    // not affect the atmosphere keeps its authored ground illuminance and lights no sky. S5B: averaged over the sun's disk near the
    // horizon (SkyAtmosphereModel::DiskTransmittance), so the light fades while the disk sets.
    if(atmosphere && snapshot->sunDirectional)
    {
        if(snapshot->sunDirectional->affectsAtmosphere)
        {
            const Vector3 travel = candidate.sun.direction;
            const double length = std::sqrt(double(travel.x) * travel.x + double(travel.y) * travel.y + double(travel.z) * travel.z);
            const Vector3 toSun = length > 0.0 ? Vector3{float(-travel.x / length), float(-travel.y / length),
                float(-travel.z / length)} : Vector3{0.0f, 1.0f, 0.0f};
            const SkyAtmosphereModel::Rgb transmittance = SkyAtmosphereModel::DiskTransmittance(atmosphere->settings,
                atmosphere->cameraAltitudeMeters, toSun, snapshot->sunDirectional->angularRadius);
            const Vector3 ground{float(candidate.sun.color.x * transmittance[0]), float(candidate.sun.color.y * transmittance[1]),
                float(candidate.sun.color.z * transmittance[2])};
            const double luminance = Photometry::Luminance(ground);
            candidate.sunThroughAtmosphere = true;
            candidate.sunTransmittance = {float(transmittance[0]), float(transmittance[1]), float(transmittance[2])};

            if(luminance > 0.0)
            {
                candidate.sun.color = Photometry::UnitLuminanceWorkingColor(ground);
                candidate.sun.intensity = float(double(candidate.sun.intensity) * luminance);
            }
            else
            {
                candidate.sun.intensity = 0.0f;
            }
        }
        else
        {
            candidate.atmosphereSun.irradiance = {0.0f, 0.0f, 0.0f};
        }
    }

    candidate.table.lights.reserve(snapshot->additionalLights.size());
    candidate.tableLightIDs.reserve(snapshot->additionalLights.size());
    bool moonFlagged = false;

    for(const ResolvedSceneLight& source : snapshot->additionalLights)
    {
        GPULight record{};
        ResolvedSceneLight light = source;
        bool workingColor = false;

        // Physical sky S5: the moon, the first further Directional that affects the atmosphere. Its table entry is its light at the
        // ground: the above-atmosphere value times the transmittance toward it (zero below the horizon).
        if(atmosphere && !candidate.moonPresent && light.type == LightType::Directional && light.affectsAtmosphere)
        {
            const Vector3 travel = light.direction;
            const double length = std::sqrt(double(travel.x) * travel.x + double(travel.y) * travel.y + double(travel.z) * travel.z);
            const Vector3 toMoon = length > 0.0 ? Vector3{float(-travel.x / length), float(-travel.y / length),
                float(-travel.z / length)} : Vector3{0.0f, 1.0f, 0.0f};
            const Vector3 tint = Photometry::UnitLuminanceColor(light.color, light.colorInput);
            candidate.moonPresent = true;
            candidate.moonAngularRadius = light.angularRadius;
            candidate.moonCelestial = light.celestial;
            candidate.atmosphereMoon.direction = travel;
            candidate.atmosphereMoon.irradiance = tint * float(double(light.intensity) * renderScale);
            candidate.atmosphereMoon.referenceEV100 = settings.referenceEV100;
            const SkyAtmosphereModel::Rgb transmittance = SkyAtmosphereModel::DiskTransmittance(atmosphere->settings,
                atmosphere->cameraAltitudeMeters, toMoon, light.angularRadius);
            const Vector3 ground{float(tint.x * transmittance[0]), float(tint.y * transmittance[1]), float(tint.z * transmittance[2])};
            const double luminance = Photometry::Luminance(ground);
            light.color = luminance > 0.0 ? Photometry::UnitLuminanceWorkingColor(ground) : tint;
            light.intensity = luminance > 0.0 ? float(double(light.intensity) * luminance) : 0.0f;
            candidate.moonGroundIrradiance = light.color * float(double(light.intensity) * renderScale);
            // The moon's color is now in the working space; PackLight must not convert it again.
            workingColor = true;
        }

        if(!PackLight(light, renderScale, record, workingColor))
        {
            return Fail(error, "A scene Light is not finite; lighting was not published.");
        }

        // S5B: the moon's record is flagged for the clouds' moon shadow (GPULight::padding[0]).
        if(candidate.moonPresent && candidate.tableLightIDs.size() == candidate.table.lights.size() && !moonFlagged &&
            light.type == LightType::Directional && light.affectsAtmosphere && atmosphere)
        {
            record.padding[0] = 1.0f;
            moonFlagged = true;
        }

        // Area lights: the record names its extension values by index.
        if(light.type == LightType::Area)
        {
            if(candidate.table.areaLights.size() >= AreaLightMaximumCount)
            {
                return Fail(error, "Scene lighting exceeds the Area Light limit (65535).");
            }

            record.padding[2] = float(candidate.table.areaLights.size());
            candidate.table.areaLights.push_back(ResolveAreaLight(light, record));
        }

        candidate.table.lights.push_back(record);
        candidate.tableLightIDs.push_back(light.objectID);
        ++candidate.table.lightCount;
    }

    lighting = candidate;
    return true;
}

std::uint64_t NextFrameLightingIdentity()
{
    static std::atomic<std::uint64_t> next{0};
    return ++next;
}

bool PatchFrameLighting(const FrameLighting& base, const SceneLightingSnapshot& snapshot, FrameLighting& lighting)
{
    if(!ValidateSceneLightingSettings(snapshot.lightingSettings) ||
        snapshot.additionalLights.size() + snapshot.removedLights.size() != base.table.lights.size() ||
        base.table.lightCount != base.table.lights.size() || base.tableLightIDs.size() != base.table.lights.size() ||
        (!snapshot.removedLights.empty() && !snapshot.patchedLights.empty()) || !base.table.areaLights.empty())
    {
        // Area lights: a table with Area Lights is always rebuilt (their extension values are indexed by area order).
        return false;
    }

    // 6b: removed Point and Spot records leave the table in place order; nothing else changes.
    if(!snapshot.removedLights.empty())
    {
        for(const std::uint32_t index : snapshot.removedLights)
        {
            if(index >= base.table.lights.size() || base.table.lights[index].type == static_cast<std::uint32_t>(LightType::Directional))
            {
                return false;
            }
        }

        FrameLighting candidate = base;

        for(auto index = snapshot.removedLights.rbegin(); index != snapshot.removedLights.rend(); ++index)
        {
            candidate.table.lights.erase(candidate.table.lights.begin() + *index);
            candidate.tableLightIDs.erase(candidate.tableLightIDs.begin() + *index);
        }

        candidate.table.lightCount = static_cast<std::uint32_t>(candidate.table.lights.size());
        candidate.identity = NextFrameLightingIdentity();
        candidate.patchedFromIdentity = base.identity;
        candidate.patchedRecords.clear();
        candidate.removedRecords = snapshot.removedLights;
        lighting = std::move(candidate);
        return true;
    }

    const double renderScale = Photometry::RenderScale(snapshot.lightingSettings.referenceEV100);
    std::vector<GPULight> records;
    records.reserve(snapshot.patchedLights.size());

    for(const std::uint32_t index : snapshot.patchedLights)
    {
        const ResolvedSceneLight& light = snapshot.additionalLights[index];
        GPULight record{};

        if(index >= base.table.lights.size() || light.type == LightType::Directional ||
            base.table.lights[index].type == static_cast<std::uint32_t>(LightType::Directional) || !PackLight(light, renderScale, record))
        {
            return false;
        }

        records.push_back(record);
    }

    FrameLighting candidate = base;

    for(std::size_t entry = 0; entry < records.size(); ++entry)
    {
        candidate.table.lights[snapshot.patchedLights[entry]] = records[entry];
    }

    candidate.identity = NextFrameLightingIdentity();
    candidate.patchedFromIdentity = base.identity;
    candidate.patchedRecords = snapshot.patchedLights;
    candidate.removedRecords.clear();

    lighting = std::move(candidate);
    return true;
}

namespace
{
    // The largest channel's change relative to the larger of the two values' largest channel (0 when both are black).
    float RelativeRadianceChange(const float (&left)[3], const float (&right)[3])
    {
        float scale = 0.0f;
        float change = 0.0f;

        for(int channel = 0; channel < 3; ++channel)
        {
            scale = std::max(scale, std::max(std::abs(left[channel]), std::abs(right[channel])));
            change = std::max(change, std::abs(left[channel] - right[channel]));
        }

        return scale > 0.0f ? change / scale : 0.0f;
    }

    float RelativeChange(float left, float right)
    {
        const float scale = std::max(std::abs(left), std::abs(right));
        return scale > 0.0f ? std::abs(left - right) / scale : 0.0f;
    }

    float Dot3(const float (&left)[3], const float (&right)[3])
    {
        return left[0] * right[0] + left[1] * right[1] + left[2] * right[2];
    }

    float Length3(const float (&value)[3])
    {
        return std::sqrt(Dot3(value, value));
    }

    // Whether two direction vectors (any length) are more than `cosine` apart; a zero vector compares as unchanged.
    bool Turned(const float (&left)[3], const float (&right)[3], float cosine)
    {
        const float lengths = Length3(left) * Length3(right);
        return lengths > 0.0f && Dot3(left, right) < cosine * lengths;
    }

    double Luminance3(const float (&value)[3])
    {
        return ColorSpace::WorkingLuminance(value);
    }

    bool UniqueIDs(const std::vector<std::string>& ids)
    {
        std::unordered_set<std::string_view> seen;
        seen.reserve(ids.size());

        for(const std::string& id : ids)
        {
            if(id.empty() || !seen.emplace(id).second)
            {
                return false;
            }
        }

        return true;
    }

    // UniqueIDs over a frame lighting's table IDs, remembered on it.
    bool UniqueTableIDs(const FrameLighting& lighting)
    {
        if(lighting.idsUnique < 0)
        {
            lighting.idsUnique = UniqueIDs(lighting.tableLightIDs) ? 1 : 0;
        }

        return lighting.idsUnique == 1;
    }
}

bool LightingJumpExceeds(double before, double after, double floor, double ratio)
{
    const double base = std::max(floor, LightingCutFloor);
    const double low = std::max(0.0, std::min(before, after));
    const double high = std::max(0.0, std::max(before, after));
    return std::isfinite(low) && std::isfinite(high) && (high + base) > ratio * (low + base);
}

namespace
{
    // S5B: the history cut of DetectLightingDiscontinuities: the sun, then the table's Directionals (matched by ID when the IDs are
    // usable, else by index). Each is a jump when its illuminance changes by more than LightingCutRatio above the floor, or when it
    // turns by more than the directional threshold while brighter than the floor (a dim light turning changes nothing visible).
    bool HistoryCut(const FrameLighting& previous, const FrameLighting& current, double floor, float directionalCosine, bool byID)
    {
        const double base = std::max(floor, LightingCutFloor);
        const auto jumped = [&](const float (&before)[3], const float (&after)[3], const float (&beforeDirection)[3],
            const float (&afterDirection)[3])
        {
            const double a = Luminance3(before);
            const double b = Luminance3(after);
            return LightingJumpExceeds(a, b, base) || (std::max(a, b) > base && Turned(beforeDirection, afterDirection, directionalCosine));
        };

        {
            const float before[3] = {previous.sun.color.x * previous.sun.intensity, previous.sun.color.y * previous.sun.intensity,
                previous.sun.color.z * previous.sun.intensity};
            const float after[3] = {current.sun.color.x * current.sun.intensity, current.sun.color.y * current.sun.intensity,
                current.sun.color.z * current.sun.intensity};
            const float beforeDirection[3] = {previous.sun.direction.x, previous.sun.direction.y, previous.sun.direction.z};
            const float afterDirection[3] = {current.sun.direction.x, current.sun.direction.y, current.sun.direction.z};

            if(jumped(before, after, beforeDirection, afterDirection))
            {
                return true;
            }
        }

        const std::size_t previousCount = std::min<std::size_t>(previous.table.lightCount, previous.table.lights.size());
        const std::size_t currentCount = std::min<std::size_t>(current.table.lightCount, current.table.lights.size());
        const auto isDirectional = [](const GPULight& light) { return light.type == static_cast<std::uint32_t>(LightType::Directional); };
        const float black[3] = {0.0f, 0.0f, 0.0f};
        std::vector<bool> matched(previousCount, false);

        // Matching by ID through an index (the IDs are unique when byID is set): the same match the pairwise search found,
        // without its quadratic cost (8,192 lights: about 67 million string comparisons per frame with a changed light).
        std::unordered_map<std::string_view, std::size_t> previousByID;

        const bool sameOrder = byID && previous.tableLightIDs == current.tableLightIDs;

        if(byID && !sameOrder)
        {
            previousByID.reserve(previousCount);

            for(std::size_t candidate = 0; candidate < previousCount; ++candidate)
            {
                previousByID.emplace(previous.tableLightIDs[candidate], candidate);
            }
        }

        for(std::size_t index = 0; index < currentCount; ++index)
        {
            const GPULight& light = current.table.lights[index];
            std::size_t match = previousCount;

            if(sameOrder)
            {
                match = index;
            }
            else if(byID)
            {
                const auto found = previousByID.find(current.tableLightIDs[index]);
                match = found != previousByID.end() ? found->second : previousCount;
            }
            else if(index < previousCount)
            {
                match = index;
            }

            if(match < previousCount)
            {
                matched[match] = true;
            }

            const bool wasDirectional = match < previousCount && isDirectional(previous.table.lights[match]);

            if(!isDirectional(light) && !wasDirectional)
            {
                continue;
            }

            // A Directional that appears, disappears or changes type is a jump from or to black.
            const GPULight& before = match < previousCount ? previous.table.lights[match] : light;
            const bool sameKind = match < previousCount && isDirectional(light) && wasDirectional;

            if(jumped(sameKind || wasDirectional ? before.radiance : black, isDirectional(light) ? light.radiance : black,
                before.direction, light.direction))
            {
                return true;
            }
        }

        for(std::size_t index = 0; index < previousCount; ++index)
        {
            if(!matched[index] && isDirectional(previous.table.lights[index]) &&
                LightingJumpExceeds(Luminance3(previous.table.lights[index].radiance), 0.0, base))
            {
                return true;
            }
        }

        return false;
    }
}

LightingDiscontinuities DetectLightingDiscontinuities(const FrameLighting& previous, const FrameLighting& current,
    float relativeThreshold, float directionalDegrees, std::size_t maxRegions, double cutFloor)
{
    LightingDiscontinuities result;
    const float directionalCosine = std::cos(directionalDegrees * 3.14159265358979f / 180.0f);
    // A local light's own turn (a spot swinging round) counts only when it is large: its cone sweeps new surfaces.
    const float localCosine = std::cos(30.0f * 3.14159265358979f / 180.0f);

    // ECS phase 6: `current` patched from `previous` differs from it only in its patched Point and Spot records (same sun, same
    // IDs and order, every other record bit for bit equal), and an equal record changes nothing below: only those are examined,
    // in index order as the full pass would. No Directional changed, so there is no history cut.
    if(previous.identity != 0 && current.patchedFromIdentity == previous.identity)
    {
        const auto addPatchedRegion = [&](const GPULight& light)
        {
            const float radius = std::abs(light.range);

            if(!(radius > 0.0f) || !std::isfinite(radius))
            {
                result.global = true;
                return;
            }

            result.regions.push_back({light.position[0], light.position[1], light.position[2], radius});
        };

        for(const std::uint32_t index : current.removedRecords)
        {
            if(!result.global)
            {
                addPatchedRegion(previous.table.lights[index]);
            }
        }

        for(const std::uint32_t index : current.patchedRecords)
        {
            if(result.global)
            {
                break;
            }

            const GPULight& before = previous.table.lights[index];
            const GPULight& light = current.table.lights[index];
            bool changed = light.type != before.type || RelativeRadianceChange(before.radiance, light.radiance) > relativeThreshold;
            const float moved[3] = {light.position[0] - before.position[0], light.position[1] - before.position[1],
                light.position[2] - before.position[2]};
            changed = changed || RelativeChange(std::abs(before.range), std::abs(light.range)) > relativeThreshold ||
                Length3(moved) > 0.5f * std::max(std::abs(before.range), std::abs(light.range));

            if(light.type == static_cast<std::uint32_t>(LightType::Spot) || light.type == GPULightTypeArea)
            {
                changed = changed || std::abs(light.cosOuterCone - before.cosOuterCone) > 0.05f ||
                    std::abs(light.cosInnerCone - before.cosInnerCone) > 0.05f ||
                    (Length3(light.radiance) > 0.0f && Turned(before.direction, light.direction, localCosine));
            }

            if(changed)
            {
                addPatchedRegion(light);

                if(Length3(moved) > 0.0f || before.range != light.range)
                {
                    addPatchedRegion(before);
                }
            }
        }

        if(result.global || result.regions.size() > maxRegions)
        {
            result.global = true;
            result.regions.clear();
        }

        return result;
    }
    {
        const std::size_t previousLights = std::min<std::size_t>(previous.table.lightCount, previous.table.lights.size());
        const std::size_t currentLights = std::min<std::size_t>(current.table.lightCount, current.table.lights.size());
        const bool usableIDs = previous.tableLightIDs.size() == previousLights && current.tableLightIDs.size() == currentLights &&
            UniqueTableIDs(previous) && UniqueTableIDs(current);
        result.historyCut = HistoryCut(previous, current, cutFloor, directionalCosine, usableIDs);
    }

    // The sun (render units: color times intensity) and its direction.
    {
        const float before[3] = {previous.sun.color.x * previous.sun.intensity, previous.sun.color.y * previous.sun.intensity,
            previous.sun.color.z * previous.sun.intensity};
        const float after[3] = {current.sun.color.x * current.sun.intensity, current.sun.color.y * current.sun.intensity,
            current.sun.color.z * current.sun.intensity};
        const float beforeDirection[3] = {previous.sun.direction.x, previous.sun.direction.y, previous.sun.direction.z};
        const float afterDirection[3] = {current.sun.direction.x, current.sun.direction.y, current.sun.direction.z};
        const bool lit = Length3(before) > 0.0f || Length3(after) > 0.0f;

        if(RelativeRadianceChange(before, after) > relativeThreshold ||
            (lit && Turned(beforeDirection, afterDirection, directionalCosine)))
        {
            result.global = true;
            return result;
        }
    }

    const std::size_t previousCount = std::min<std::size_t>(previous.table.lightCount, previous.table.lights.size());
    const std::size_t currentCount = std::min<std::size_t>(current.table.lightCount, current.table.lights.size());
    const bool byID = previous.tableLightIDs.size() == previousCount && current.tableLightIDs.size() == currentCount &&
        UniqueTableIDs(previous) && UniqueTableIDs(current);

    if(!byID && previousCount != currentCount)
    {
        result.global = true;
        return result;
    }

    const auto addRegion = [&](const GPULight& light)
    {
        const float radius = std::abs(light.range);

        if(light.type == static_cast<std::uint32_t>(LightType::Directional) || !(radius > 0.0f) || !std::isfinite(radius))
        {
            result.global = true;
            return;
        }

        result.regions.push_back({light.position[0], light.position[1], light.position[2], radius});
    };

    // One matched light: a Directional's change is global; a local light's influence sphere before and after when it changed.
    const auto examine = [&](const GPULight& before, const GPULight& light)
    {
        const bool directional = light.type == static_cast<std::uint32_t>(LightType::Directional) ||
            before.type == static_cast<std::uint32_t>(LightType::Directional);
        bool changed = light.type != before.type || RelativeRadianceChange(before.radiance, light.radiance) > relativeThreshold;

        if(directional)
        {
            const bool lit = Length3(before.radiance) > 0.0f || Length3(light.radiance) > 0.0f;

            if(changed || (lit && Turned(before.direction, light.direction, directionalCosine)))
            {
                result.global = true;
            }

            return;
        }

        const float moved[3] = {light.position[0] - before.position[0], light.position[1] - before.position[1],
            light.position[2] - before.position[2]};
        changed = changed || RelativeChange(std::abs(before.range), std::abs(light.range)) > relativeThreshold ||
            Length3(moved) > 0.5f * std::max(std::abs(before.range), std::abs(light.range));

        if(light.type == static_cast<std::uint32_t>(LightType::Spot) || light.type == GPULightTypeArea)
        {
            changed = changed || std::abs(light.cosOuterCone - before.cosOuterCone) > 0.05f ||
                std::abs(light.cosInnerCone - before.cosInnerCone) > 0.05f ||
                (Length3(light.radiance) > 0.0f && Turned(before.direction, light.direction, localCosine));
        }

        if(changed)
        {
            addRegion(light);

            // A light that also moved or changed range leaves stale light where it was.
            if(Length3(moved) > 0.0f || before.range != light.range)
            {
                addRegion(before);
            }
        }
    };

    std::unordered_map<std::string_view, std::size_t> previousIndex;

    // ECS phase 6: the same IDs in the same order (a light moved, nothing was added or removed) match by index, as the lookup
    // would; the index is built only when the order differs.
    const bool sameOrder = byID && previous.tableLightIDs == current.tableLightIDs;

    if(byID && !sameOrder)
    {
        previousIndex.reserve(previousCount);

        for(std::size_t index = 0; index < previousCount; ++index)
        {
            previousIndex.emplace(previous.tableLightIDs[index], index);
        }
    }

    std::vector<bool> matched(previousCount, false);

    for(std::size_t index = 0; index < currentCount && !result.global; ++index)
    {
        const GPULight& light = current.table.lights[index];
        std::size_t match = index;

        if(byID && !sameOrder)
        {
            const auto found = previousIndex.find(current.tableLightIDs[index]);

            if(found == previousIndex.end())
            {
                addRegion(light);
                continue;
            }

            match = found->second;
        }

        matched[match] = true;
        examine(previous.table.lights[match], light);
    }

    for(std::size_t index = 0; index < previousCount && !result.global; ++index)
    {
        if(!matched[index])
        {
            addRegion(previous.table.lights[index]);
        }
    }

    if(result.global || result.regions.size() > maxRegions)
    {
        result.global = true;
        result.regions.clear();
    }

    return result;
}

bool SameLocalLightInputs(const SceneLightTable& left, const SceneLightTable& right)
{
    std::uint32_t leftIndex = 0;
    std::uint32_t rightIndex = 0;
    const auto skipDirectionals = [](const SceneLightTable& table, std::uint32_t& index)
    {
        // Matter MP5: nor the ember light block (placeholders; their GPU records change every frame anyway).
        while(index < table.lightCount && (table.lights[index].type == static_cast<std::uint32_t>(LightType::Directional) ||
            IsMatterEmberLight(table.lights[index])))
        {
            ++index;
        }
    };

    for(;;)
    {
        skipDirectionals(left, leftIndex);
        skipDirectionals(right, rightIndex);

        if(leftIndex == left.lightCount || rightIndex == right.lightCount)
        {
            return leftIndex == left.lightCount && rightIndex == right.lightCount;
        }

        if(!(left.lights[leftIndex] == right.lights[rightIndex]))
        {
            return false;
        }

        ++leftIndex;
        ++rightIndex;
    }
}
