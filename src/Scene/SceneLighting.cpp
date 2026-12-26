#include "Scene/SceneLighting.h"

#include "Scene/SceneDocument.h"
#include "Scene/SceneHierarchyTransforms.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>

namespace
{
    // Same thresholds as CAM.4's Camera view basis (RenderView.cpp), so a transform that can
    // orient a Camera can orient a Light and vice versa.
    constexpr float kMinimumAxisLength = 1.0e-4f;
    constexpr float kMaximumBasisShear = 1.0e-3f;

    bool Fail(std::string* error, const std::string& message)
    {
        if(error)
        {
            *error = message;
        }

        return false;
    }

    // Normalized, orthogonal, right-handed world axes of an affine matrix, or a reason why not.
    bool ExtractCheckedBasis(const Matrix4& world, Vector3& right, Vector3& up, Vector3& forward, std::string* error)
    {
        const Vector3 xAxis{world.m[0][0], world.m[1][0], world.m[2][0]};
        const Vector3 yAxis{world.m[0][1], world.m[1][1], world.m[2][1]};
        const Vector3 zAxis{world.m[0][2], world.m[1][2], world.m[2][2]};

        if(xAxis.Length() < kMinimumAxisLength || yAxis.Length() < kMinimumAxisLength ||
            zAxis.Length() < kMinimumAxisLength)
        {
            return Fail(error, "Light world transform is singular (an axis has near-zero scale).");
        }

        right = xAxis.Normalized();
        up = yAxis.Normalized();
        forward = zAxis.Normalized();
        const bool sheared = std::abs(Vector3::Dot(right, up)) > kMaximumBasisShear ||
            std::abs(Vector3::Dot(right, forward)) > kMaximumBasisShear ||
            std::abs(Vector3::Dot(up, forward)) > kMaximumBasisShear;

        if(sheared)
        {
            return Fail(error, "Light world transform is sheared; parent scale must keep its axes orthogonal.");
        }

        if(Vector3::Dot(Vector3::Cross(up, forward), right) <= 0.0f)
        {
            return Fail(error, "Light world transform is reflected (negative scale); use positive scale.");
        }

        return true;
    }
}

bool ResolveLightWorldPlacement(const Matrix4& world, LightType type, Vector3& position, Vector3& direction,
    std::string* error)
{
    if(!SceneHierarchy::IsFiniteAffine(world))
    {
        return Fail(error, "Light world transform is not a finite affine matrix.");
    }

    const Vector3 candidatePosition{world.m[0][3], world.m[1][3], world.m[2][3]};
    Vector3 candidateDirection{0.0f, 0.0f, 1.0f};

    // A Point Light emits in every direction; its orientation is irrelevant and is not checked.
    if(type != LightType::Point)
    {
        Vector3 right;
        Vector3 up;

        if(!ExtractCheckedBasis(world, right, up, candidateDirection, error))
        {
            return false;
        }
    }

    position = candidatePosition;
    direction = candidateDirection;
    return true;
}

bool ResolveAreaLightTangent(const Matrix4& world, Vector3& tangent, std::string* error)
{
    if(!SceneHierarchy::IsFiniteAffine(world))
    {
        return Fail(error, "Light world transform is not a finite affine matrix.");
    }

    Vector3 right;
    Vector3 up;
    Vector3 forward;

    if(!ExtractCheckedBasis(world, right, up, forward, error))
    {
        return false;
    }

    tangent = right;
    return true;
}

std::vector<AreaLightWireframePart> BuildAreaLightWireframeModels(const Matrix4& rigidWorld, const LightComponent& light)
{
    constexpr float Flat = 1.0e-4f;
    std::vector<AreaLightWireframePart> parts;
    const bool disk = light.areaShape == AreaLightShape::Disk;
    const float width = disk ? light.areaDiameter : light.areaWidth;
    const float height = disk ? light.areaDiameter : light.areaHeight;

    if(disk)
    {
        const float radius = 0.5f * light.areaDiameter;
        // The unit ring lies in the XZ plane (a Cylinder of no height); turned into the panel's XY plane.
        parts.push_back({rigidWorld * Matrix4::RotationX(1.57079632679f) * Matrix4::Scale(radius, radius, radius),
            AreaLightWireframeShape::Ring});
    }
    else
    {
        parts.push_back({rigidWorld * Matrix4::Scale(width, height, Flat), AreaLightWireframeShape::Box});
    }

    // The emission direction, as long as half the panel (at least 25 cm).
    const float arrowLength = (std::max)(0.25f, 0.5f * (std::max)(width, height));
    parts.push_back({rigidWorld * Matrix4::Scale(0.25f * width, 0.25f * height, arrowLength), AreaLightWireframeShape::Arrows});

    if(disk)
    {
        return parts;
    }

    for(std::uint32_t flap = 0; flap < AreaLightFlapCount; ++flap)
    {
        const float length = light.barnDoorLengths[flap];
        const float angle = light.barnDoorAngles[flap];

        if(!(length > 0.0f) || angle >= LightComponent::MaximumBarnDoorAngle - 1.0e-4f)
        {
            continue;
        }

        // Side: the outward panel axis of the flap's edge; edge: the axis along it.
        const Vector3 side = flap == AreaLightFlapRight ? Vector3{1.0f, 0.0f, 0.0f} : flap == AreaLightFlapLeft ?
            Vector3{-1.0f, 0.0f, 0.0f} : flap == AreaLightFlapTop ? Vector3{0.0f, 1.0f, 0.0f} : Vector3{0.0f, -1.0f, 0.0f};
        const Vector3 edge{-side.y, side.x, 0.0f};
        const float halfExtent = 0.5f * (flap < AreaLightFlapTop ? width : height);
        const float edgeLength = flap < AreaLightFlapTop ? height : width;
        const Vector3 lean = side * std::sin(angle) + Vector3{0.0f, 0.0f, 1.0f} * std::cos(angle);
        const Vector3 flapNormal = Vector3::Cross(edge, lean);
        const Vector3 centre = side * halfExtent + lean * (0.5f * length);
        Matrix4 frame = Matrix4::Identity();
        const Vector3 columns[4] = {edge, lean, flapNormal, centre};

        for(int column = 0; column < 4; ++column)
        {
            frame.m[0][column] = columns[column].x;
            frame.m[1][column] = columns[column].y;
            frame.m[2][column] = columns[column].z;
        }

        parts.push_back({rigidWorld * frame * Matrix4::Scale(edgeLength, length, Flat), AreaLightWireframeShape::Box});
    }

    return parts;
}

bool BuildLightRigidWorld(const Matrix4& world, Matrix4& rigidWorld, std::string* error)
{
    if(!SceneHierarchy::IsFiniteAffine(world))
    {
        return Fail(error, "Light world transform is not a finite affine matrix.");
    }

    Vector3 right;
    Vector3 up;
    Vector3 forward;

    if(!ExtractCheckedBasis(world, right, up, forward, error))
    {
        return false;
    }

    Matrix4 candidate = Matrix4::Identity();
    const Vector3 columns[4] = {right, up, forward, {world.m[0][3], world.m[1][3], world.m[2][3]}};

    for(int column = 0; column < 4; ++column)
    {
        candidate.m[0][column] = columns[column].x;
        candidate.m[1][column] = columns[column].y;
        candidate.m[2][column] = columns[column].z;
    }

    rigidWorld = candidate;
    return true;
}

Matrix4 BuildPointLightWireframeModel(const Vector3& position, float range)
{
    return Matrix4::Translation(position) * Matrix4::Scale({range, range, range});
}

Matrix4 BuildSpotLightConeModel(const Matrix4& rigidWorld, float range, float coneHalfAngle)
{
    // The unit ring at z = 1 with radius 1 becomes a ring at range * cos(angle) with radius
    // range * sin(angle), so every apex-to-ring edge is exactly range long.
    const float radius = range * std::sin(coneHalfAngle);
    const float length = range * std::cos(coneHalfAngle);

    return rigidWorld * Matrix4::Scale({radius, radius, length});
}

Matrix4 BuildDirectionalLightArrowsModel(const Matrix4& rigidWorld)
{
    const float length = DirectionalLightDisplayLength;

    return rigidWorld * Matrix4::Scale({length, length, length});
}

const SceneObjectDocument* FindDirectionalShadowOwner(const SceneDocument& document)
{
    for(const auto& object : document.objects)
    {
        if(object.light && object.light->enabled && object.light->type == LightType::Directional)
        {
            return &object;
        }
    }

    return nullptr;
}

bool LightExtractionEnabled()
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_ECS_EXTRACTION");
        return value == nullptr || std::string_view(value) != "0";
    }();

    return enabled;
}

bool BuildSceneLightingSnapshot(const SceneDocument& document,
    const std::function<std::optional<Matrix4>(const SceneObjectDocument&)>& worldOf,
    SceneLightingSnapshot& snapshot, std::string* error)
{
    std::vector<SceneLightSource> lights;
    std::unordered_map<std::string_view, const SceneObjectDocument*> objects;

    for(const auto& object : document.objects)
    {
        if(object.light)
        {
            lights.push_back({object.id, &*object.light});
            objects.emplace(object.id, &object);
        }
    }

    return BuildSceneLightingSnapshot(lights, document.lightingSettings,
        [&](std::string_view id) { return worldOf(*objects.at(id)); },
        [&](std::string_view id) { return objects.at(id)->name; }, snapshot, error);
}

bool BuildSceneLightingSnapshot(std::span<const SceneLightSource> lights, const SceneLightingSettings& lightingSettings,
    const std::function<std::optional<Matrix4>(std::string_view id)>& worldOf,
    const std::function<std::string(std::string_view id)>& nameOf, SceneLightingSnapshot& snapshot, [[maybe_unused]] std::string* error)
{
    SceneLightingSnapshot candidate;
    candidate.lightingSettings = lightingSettings;
    // The first enabled Directional is the sun (FindDirectionalShadowOwner's rule).
    const SceneLightSource* shadowOwner = nullptr;

    for(const SceneLightSource& source : lights)
    {
        if(source.light->enabled && source.light->type == LightType::Directional)
        {
            shadowOwner = &source;
            break;
        }
    }

    // Document order is the deterministic light order; identity is the stable object ID.
    for(const SceneLightSource& source : lights)
    {
        const LightComponent& light = *source.light;

        if(!light.enabled)
        {
            continue;
        }

        // A validated document never carries an invalid Light; recheck anyway, since a bad value
        // must never reach the GPU table.
        const auto world = worldOf(source.id);
        ResolvedSceneLight resolved;

        if(!world || !ValidateLightComponent(light) ||
            !ResolveLightWorldPlacement(*world, light.type, resolved.position, resolved.direction))
        {
            candidate.rejectedNames.push_back(nameOf(source.id));
            continue;
        }

        resolved.type = light.type;
        resolved.color = light.color;
        resolved.colorInput = light.colorInput;
        resolved.intensity = light.intensity;
        resolved.angularRadius = light.angularRadius;
        resolved.sourceRadius = light.sourceRadius;
        resolved.affectsAtmosphere = light.affectsAtmosphere;
        resolved.range = light.range;
        resolved.rangeAttenuation = light.rangeAttenuation;
        resolved.innerConeAngle = light.innerConeAngle;
        resolved.outerConeAngle = light.outerConeAngle;
        resolved.objectID = std::string(source.id);

        // Area lights: the panel's frame and shape.
        if(light.type == LightType::Area)
        {
            if(!ResolveAreaLightTangent(*world, resolved.tangent))
            {
                candidate.rejectedNames.push_back(nameOf(source.id));
                continue;
            }

            resolved.areaShape = light.areaShape;
            resolved.areaWidth = light.areaWidth;
            resolved.areaHeight = light.areaHeight;
            resolved.areaDiameter = light.areaDiameter;
            resolved.areaTwoSided = light.areaTwoSided;
            resolved.areaSpread = light.areaSpread;
            resolved.barnDoorAngles = light.barnDoorAngles;
            resolved.barnDoorLengths = light.barnDoorLengths;
            resolved.areaSourceTexture = light.areaSourceTexture;
        }
        else if(light.type == LightType::Directional)
        {
            ResolvedCelestialBody& celestial = resolved.celestial;
            celestial.surfaceTexture = light.surfaceTexture;
            celestial.limbDarkening = light.limbDarkening;
            celestial.surfaceRotation = light.surfaceRotation;
            celestial.surfaceSpin = light.surfaceSpin;
            celestial.flipbookColumns = light.flipbookColumns;
            celestial.flipbookRows = light.flipbookRows;
            celestial.flipbookFramesPerSecond = light.flipbookFramesPerSecond;
            celestial.glowIntensity = light.glowIntensity;
            celestial.glowRadius = light.glowRadius;
            celestial.glowFalloff = light.glowFalloff;
            celestial.glowTexture = light.glowTexture;
        }

        if(&source == shadowOwner)
        {
            candidate.sunDirectional = resolved;
        }
        else
        {
            candidate.additionalLights.push_back(resolved);
        }
    }

    snapshot = std::move(candidate);
    return true;
}

namespace
{
    bool SameBits(const void* left, const void* right, std::size_t bytes)
    {
        return std::memcmp(left, right, bytes) == 0;
    }

    bool SameResolvedLight(const ResolvedSceneLight& left, const ResolvedSceneLight& right)
    {
        return left.type == right.type && SameBits(&left.position, &right.position, sizeof(Vector3)) &&
            SameBits(&left.direction, &right.direction, sizeof(Vector3)) && SameBits(&left.color, &right.color, sizeof(Vector3)) &&
            SameBits(&left.intensity, &right.intensity, sizeof(float)) &&
            SameBits(&left.angularRadius, &right.angularRadius, sizeof(float)) &&
            SameBits(&left.sourceRadius, &right.sourceRadius, sizeof(float)) &&
            SameBits(&left.range, &right.range, sizeof(float)) && left.rangeAttenuation == right.rangeAttenuation &&
            SameBits(&left.innerConeAngle, &right.innerConeAngle, sizeof(float)) &&
            SameBits(&left.outerConeAngle, &right.outerConeAngle, sizeof(float)) && left.objectID == right.objectID &&
            SameBits(&left.tangent, &right.tangent, sizeof(Vector3)) && left.areaShape == right.areaShape &&
            SameBits(&left.areaWidth, &right.areaWidth, sizeof(float)) && SameBits(&left.areaHeight, &right.areaHeight, sizeof(float)) &&
            SameBits(&left.areaDiameter, &right.areaDiameter, sizeof(float)) && left.areaTwoSided == right.areaTwoSided &&
            SameBits(&left.areaSpread, &right.areaSpread, sizeof(float)) &&
            SameBits(left.barnDoorAngles.data(), right.barnDoorAngles.data(), sizeof(float) * AreaLightFlapCount) &&
            SameBits(left.barnDoorLengths.data(), right.barnDoorLengths.data(), sizeof(float) * AreaLightFlapCount) &&
            left.areaSourceTexture == right.areaSourceTexture && left.celestial == right.celestial;
    }
}

bool SameSceneLightingContent(const SceneLightingSnapshot& left, const SceneLightingSnapshot& right)
{
    if(left.suppressLegacyDirectional != right.suppressLegacyDirectional || !(left.lightingSettings == right.lightingSettings) ||
        left.sunDirectional.has_value() != right.sunDirectional.has_value() ||
        left.additionalLights.size() != right.additionalLights.size() || left.rejectedNames != right.rejectedNames)
    {
        return false;
    }

    if(left.sunDirectional && !SameResolvedLight(*left.sunDirectional, *right.sunDirectional))
    {
        return false;
    }

    for(std::size_t index = 0; index < left.additionalLights.size(); ++index)
    {
        if(!SameResolvedLight(left.additionalLights[index], right.additionalLights[index]))
        {
            return false;
        }
    }

    return true;
}
