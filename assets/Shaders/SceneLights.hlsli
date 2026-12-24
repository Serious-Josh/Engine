#ifndef ENGINE_SCENE_LIGHTS
#define ENGINE_SCENE_LIGHTS

// LIGHT.1 unshadowed Light table; identical layout to GPULight/SceneLightConstants in ShaderData.h.
// direction is the direction light travels; radiance is the light's value in GPU render units (luminous
// intensity for Point/Spot, illuminance for Directional, times the unit-luminance tint and the scene pre-scale;
// FrameLighting.cpp), applied once. |range| is the Point/Spot influence radius; a positive range fades to zero
// approaching it (range attenuation), a negative one keeps the raw inverse-square law up to a hard cutoff.
struct GPULight
{
    float3 position;
    uint type;

    float3 direction;
    float range;

    float3 radiance;
    float cosOuterCone;

    float cosInnerCone;
    float3 padding;
};

static const uint SCENE_LIGHT_POINT = 0u;
static const uint SCENE_LIGHT_SPOT = 1u;
static const uint SCENE_LIGHT_DIRECTIONAL = 2u;
// Emissive mesh lights (2026-12-05): one record per emissive object, appended after the scene's Lights on path-traced frames
// only (MeshLights.h). Only the path tracer reads them: every other consumer reads the scene light count, which excludes
// them, and their incidence here is zero. position is the object's bounding-sphere centre, range its reach (bounding
// radius plus the largest emission range of its materials), radiance a power proxy (4 pi luminance = the object's
// estimated flux), cosOuterCone the record's index (asuint) in the mesh light buffer, cosInnerCone the bounding radius and
// padding.z (asuint) that buffer's descriptor index. Type 5: RTXDI's sun and environment kinds are 3 and 4.
static const uint SCENE_LIGHT_MESH = 5u;

// Many-light M2: the scene light table is a structured buffer of GPULight records (stride 64; SceneLightBuffer publishes
// the matching structured SRV), bound by descriptor index with the light count (SceneLightConstants). Callers read only
// indices below the count. A structured view, not a raw one: exhaustive light loops run measurably faster with it
// (Dynamic_Many_Light_StructuredBuffer_AB).
// Area lights: the Area Light helpers (extension records in the same buffer; AreaLights.hlsli).
#include "AreaLights.hlsli"

GPULight SceneLightLoad(uint lightBufferIndex, uint lightIndex)
{
    StructuredBuffer<GPULight> lights = ResourceDescriptorHeap[lightBufferIndex];
    // Area lights: their extension records live in the same buffer (AreaLights.hlsli g_sceneLightBufferIndex).
    g_sceneLightBufferIndex = lightBufferIndex;
    return lights[lightIndex];
}

// Inverse-square attenuation is evaluated no closer than 1 cm, so a surface at a Light's
// position receives a large but finite contribution.
static const float SCENE_LIGHT_MINIMUM_DISTANCE = 0.01f;

// Light radius plan (2026-12-02): a Point or Spot light's source radius (m; GPULight::padding.y, FrameLighting.cpp). 0 is a
// true point light; Directionals have none (their padding.x is the moon flag).
float SceneLightSourceRadius(GPULight light)
{
    return light.type == SCENE_LIGHT_DIRECTIONAL || light.type == SCENE_LIGHT_MESH || light.type == SCENE_LIGHT_AREA ? 0.0f :
        max(light.padding.y, 0.0f);
}

// A sphere light's unoccluded incidence relative to its intensity, L * Omega / I with L = I / (pi r^2) and the cone it
// subtends, Omega = 2 pi (1 - cos theta_max): 2 / (d^2 (1 + cos theta_max)) in a form exact for small r / d (1 / d^2 far away,
// 2 / r^2 at and inside the sphere: bounded).
float SceneLightSphereFactor(float radius, float distanceSquared)
{
    const float radiusSquared = radius * radius;

    if(!(distanceSquared > radiusSquared))
    {
        return 2.0f / max(radiusSquared, 1.0e-12f);
    }

    const float cosMaximum = sqrt(max(1.0f - radiusSquared / distanceSquared, 0.0f));
    return 2.0f / (distanceSquared * (1.0f + cosMaximum));
}

// Radiance arriving at a surface from one table Light (before BRDF and N.L), and the direction
// towards it. Point and Spot: physical inverse-square falloff, zero at and beyond |range| (every path's
// per-light culling test). With range attenuation (range > 0) it is also windowed smoothly to zero,
// saturate(1 - (d / range)^4)^2; without (range < 0) the inverse-square law holds up to the cutoff.
// Spot: additionally t^2 between the outer and inner cone cosines, the profile its flux is normalized
// over (Photometry::SpotEmissionSolidAngle). Directional: constant illuminance.
#if defined(SCENE_LIGHTS_MOON_CLOUD_SHADOW)
// Physical sky S5B: the physical sky's moon (a Directional whose padding.x is 1; FrameLighting.cpp) through the clouds' moon shadow at
// the surface. A shader defines SCENE_LIGHTS_MOON_CLOUD_SHADOW before including this file and defines this function (SkyFrame.hlsli's
// SkyFrameMoonCloudShadow with its frame information index); elsewhere the moon is not shadowed by clouds, as the sun is not.
float SceneLightMoonCloudShadow(float3 surfacePosition);
#endif

float3 EvaluateSceneLightIncidence(GPULight light, float3 surfacePosition, out float3 directionToLight)
{
    if(light.type == SCENE_LIGHT_DIRECTIONAL)
    {
        directionToLight = -light.direction;
#if defined(SCENE_LIGHTS_MOON_CLOUD_SHADOW)
        if(light.padding.x > 0.5f)
        {
            return light.radiance * SceneLightMoonCloudShadow(surfacePosition);
        }
#endif
        return light.radiance;
    }

    // Area lights: a point at the panel's centre with its cosine lobe (AL7); path tracing and the Ray Tracing mode's deferred
    // lighting evaluate the panel itself.
    if(light.type == SCENE_LIGHT_AREA)
    {
        return SceneAreaLightApproximateIncidence(light, surfacePosition, directionToLight);
    }

    float3 toLight = light.position - surfacePosition;
    float distanceSquared = dot(toLight, toLight);
    float distance = sqrt(distanceSquared);
    directionToLight = distance > 0.0f ? toLight / distance : float3(0.0f, 0.0f, 1.0f);

    // A mesh light has no incidence of its own: the path tracer samples points on its triangles (PathTraceSampleMeshLight).
    if(light.type == SCENE_LIGHT_MESH)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float range = abs(light.range);

    if(!(distance < range))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float window = 1.0f;

    if(light.range > 0.0f)
    {
        float rangeRatio = distance / range;
        float rangeRatioSquared = rangeRatio * rangeRatio;
        float fade = saturate(1.0f - rangeRatioSquared * rangeRatioSquared);
        window = fade * fade;
    }

    float clampedDistanceSquared = max(distanceSquared, SCENE_LIGHT_MINIMUM_DISTANCE * SCENE_LIGHT_MINIMUM_DISTANCE);
    float attenuation = window / clampedDistanceSquared;
    const float sourceRadius = SceneLightSourceRadius(light);

    // Light radius plan: a sphere's incidence (the same far away, bounded near it). The ray tracers aim their shadow rays at a
    // sampled point of the sphere (PathTraceSampleTableLight); this value is the same for any point.
    if(sourceRadius > 0.0f)
    {
        attenuation = window * SceneLightSphereFactor(sourceRadius, distanceSquared);
    }

    if(light.type == SCENE_LIGHT_SPOT)
    {
        float cosAngle = dot(-directionToLight, light.direction);
        float coneWidth = max(light.cosInnerCone - light.cosOuterCone, 1.0e-4f);
        float coneFactor = saturate((cosAngle - light.cosOuterCone) / coneWidth);
        attenuation *= coneFactor * coneFactor;
    }

    return light.radiance * attenuation;
}

#endif
