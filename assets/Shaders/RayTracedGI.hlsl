#include "SceneDepth.hlsli"
#include "ColorSpace.hlsli"
#include "MaterialLighting.hlsli"
#include "SceneLights.hlsli"
#include "DiffuseHDRIConfig.hlsli"

#include "PrimarySurfaceLift.hlsli"

struct GIPayload
{
    float hitDistance;
    float3 worldNormal;
    float2 uv;
    uint materialIndex;
    float3 shadingNormal;
    // Phase D ray cones (RayCone.hlsli): in, the cone's width at the ray's origin and its spread; out (GIClosestHit), coneWidth
    // holds the hit's log2 UV footprint (RAY_CONE_LEVEL_ZERO: level 0) for every material read of this hit.
    float coneWidth;
    float coneSpread;
};

struct GIVisibilityPayload
{
    uint visible;
};

#include "RayTracingInstanceData.hlsli"
#include "MaterialAlphaTest.hlsli"
#include "RayCone.hlsli"
#include "MipFeedback.hlsli"
#include "SceneRayMask.hlsli"

struct DirectionalLightConstants
{
    float3 lightDirection;
    float lightIntensity;

    float3 lightColor;
    float lightPadding;
};

ConstantBuffer<DirectionalLightConstants> lightConstants : register(b1);

cbuffer SceneLightConstants : register(b2)
{
    uint sceneLightCount;
    uint sceneLightBufferIndex;
    uint2 sceneLightPadding;
};

SamplerState materialSampler : register(s0);
SamplerState environmentSampler : register(s1);

cbuffer GIConstants : register(b0)
{
    row_major float4x4 inverseViewProjection;
    uint depthIndex;
    uint surfaceIndex;
    uint frameIndex;
    uint instanceDataIndex;
    uint materialBufferIndex;
    uint environmentIndex;
    uint diffuseIrradianceIndex;
    uint diffuseIrradianceArrayIndex;
    uint geometricNormalIndex;
    uint2 fullResolution;
    // L7: the retired signed correction's output; unused.
    uint reserved0;
    uint importanceConditionalCDFIndex;
    uint importanceMarginalCDFIndex;
    uint importanceWidth;
    uint importanceHeight;
    float importanceTotalWeight;
    // Ray Tracing mode L3: the frame's shadow data (ShadowData.hlsli), or 0xFFFFFFFF (trace shadow rays as before).
    uint shadowDataIndex;
    // L3: emission at hits (the G-buffer's emission render scale; 0 adds none).
    float emissionScale;
    // L3b: the probe volume's data (ProbeVolume.hlsli), UINT32_MAX for none.
    uint probeDataIndex;
    // L3c: the ambient occlusion from the GI ray's hit distance (R16F UAV at the GI's resolution, UINT32_MAX for none) and
    // its radius (m).
    uint aoOutputIndex;
    float aoRadius;
    // Decal phase P1 (former padding): the decal tables' frame element (SurfaceAccumulation.hlsli), or 0xFFFFFFFF.
    uint decalFrameIndex;
    uint aoPadding;
};

#include "ShadowData.hlsli"
#include "ProbeVolume.hlsli"
// Decal phase P1: decals on GI hits (GIApplyDecals).
#include "SurfaceAccumulation.hlsli"

// Decal phase P1: the hit tier on a GI hit's color and metalness (incoming: the ray's direction; coneWidth: the ray cone's
// world width at the hit, negative for level 0). The diffuse bounce reads only those two.
// p5-emissive-lights: the emission (nits) the decals at the last shaded GI hit add (GIApplyDecals; 0 without any).
static float3 g_giDecalEmission = float3(0.0f, 0.0f, 0.0f);

void GIApplyDecals(GIPayload surface, GPUMaterial material, float3 position, float3 incoming, float coneWidth,
    inout float3 albedo, inout float metallic)
{
    g_giDecalEmission = float3(0.0f, 0.0f, 0.0f);

    SurfaceAccumulationTables tables;

    [branch]
    if(!SurfaceAccumulationLoadTables(decalFrameIndex, tables))
    {
        return;
    }

    const uint decalGroups = (material.layerFlags >> GPU_MATERIAL_LAYER_DECAL_GROUP_SHIFT) & GPU_MATERIAL_LAYER_DECAL_GROUP_MASK;

    if(!SurfaceAccumulationReceives(tables, decalGroups, material.layerFlags) || !any(incoming != 0.0f))
    {
        return;
    }

    float3 geometricNormal = normalize(surface.worldNormal);
    geometricNormal = dot(geometricNormal, incoming) > 0.0f ? -geometricNormal : geometricNormal;
    SurfaceAccumulationSurface decalSurface = SurfaceAccumulationEmptySurface();
    decalSurface.cameraRelativePosition = incoming;
    decalSurface.cameraPosition = position - incoming;
    decalSurface.geometricNormal = geometricNormal;
    decalSurface.shadingNormal = geometricNormal;
    decalSurface.baseColor = albedo;
    decalSurface.roughness = material.roughness;
    decalSurface.metalness = metallic;
    decalSurface.decalGroups = decalGroups;
    decalSurface.coneWidth = coneWidth;
    decalSurface.accumulationInputs = SurfaceAccumulationMaterialInputs(material.layerFlags, material.lobeFlags);

    if(SurfaceAccumulationResolve(SURFACE_ACCUMULATION_TIER_HIT, tables, materialSampler, decalSurface))
    {
        albedo = max(decalSurface.baseColor, 0.0f);
        metallic = saturate(decalSurface.metalness);
        g_giDecalEmission = all(isfinite(decalSurface.emission)) ? max(decalSurface.emission, 0.0f) : 0.0f;
    }
}

RaytracingAccelerationStructure scene : register(t0);

RWTexture2D<float4> giTexture : register(u0);
RWTexture2D<float> hitDistanceTexture : register(u1);

float3 LoadVertexNormal(
    ByteAddressBuffer vertexBuffer,
    uint vertexIndex,
    uint vertexStride,
    uint normalOffset)
{
    uint address =
        vertexIndex * vertexStride +
        normalOffset;

    return DecodeVertexNormal(vertexBuffer.Load(address));
}

float4 LoadVertexTangent(
    ByteAddressBuffer vertexBuffer,
    uint vertexIndex,
    uint vertexStride,
    uint tangentOffset)
{
    return DecodeVertexTangent(vertexBuffer.Load(vertexIndex * vertexStride + tangentOffset));
}

float2 LoadVertexUV(
    ByteAddressBuffer vertexBuffer,
    uint vertexIndex,
    uint vertexStride,
    uint uvOffset)
{
    uint address =
        vertexIndex * vertexStride +
        uvOffset;

    uint2 packedUV =
        vertexBuffer.Load2(address);

    return asfloat(packedUV);
}

void GetTriangleVertexIndices(
    RayTracingInstanceData instanceData,
    uint primitiveIndex,
    out uint vertexIndex0,
    out uint vertexIndex1,
    out uint vertexIndex2)
{
    if(instanceData.indexed != 0)
    {
        ByteAddressBuffer indexBuffer =
            ResourceDescriptorHeap[
                NonUniformResourceIndex(
                    instanceData.indexBufferIndex
                )
            ];

        uint indexAddress =
            primitiveIndex *
            3 *
            sizeof(uint);

        vertexIndex0 =
            indexBuffer.Load(
                indexAddress + 0
            );

        vertexIndex1 =
            indexBuffer.Load(
                indexAddress + 4
            );

        vertexIndex2 =
            indexBuffer.Load(
                indexAddress + 8
            );
    }
    else
    {
        vertexIndex0 =
            primitiveIndex * 3 + 0;

        vertexIndex1 =
            primitiveIndex * 3 + 1;

        vertexIndex2 =
            primitiveIndex * 3 + 2;
    }
}

float3 SampleGIEnvironment(float3 rayDirection, float sourceMip = 0.0f)
{
    Texture2D<float4> environmentTexture = ResourceDescriptorHeap[environmentIndex];
    float2 environmentUV = DirectionToEquirectangularUV(normalize(rayDirection));
    return environmentTexture.SampleLevel(environmentSampler, environmentUV, sourceMip).rgb;
}

// Called from raygen only, after the surface trace has returned.
// Diagnostic counterpart: same material/environment evaluation, no directional lighting or rays.
float3 ShadeGIWhiteDiffuseSecondary(float3 secondaryNormal)
{
    float normalLengthSquared = dot(secondaryNormal, secondaryNormal);

    if(!all(isfinite(secondaryNormal)) || !isfinite(normalLengthSquared) || normalLengthSquared < 1.0e-8f)
    {
        return 0.0f;
    }

    float3 normal = normalize(secondaryNormal);
    TextureCube<float4> diffuseIrradiance = ResourceDescriptorHeap[diffuseIrradianceIndex];
    float3 environmentIrradiance = diffuseIrradiance.SampleLevel(materialSampler, normal, 0.0f).rgb;
    // Unit Lambertian reflectance: no secondary material lookup or weighting.
    return environmentIrradiance / PI;
}

float GISecondarySurfaceMetallic(GPUMaterial material, float2 uv, float logFootprint)
{
    float metallic = saturate(material.metallic);
    if(material.armTextureIndex != 0xFFFFFFFFu && material.preferARM != 0u)
    {
        Texture2D<float4> armTexture = ResourceDescriptorHeap[
            NonUniformResourceIndex(material.armTextureIndex)];
        float sampledMetallic = RayConeSample(armTexture, materialSampler, uv, logFootprint).b;
        // Preserve invalid samples for the caller's zero-radiance fallback.
        if(!isfinite(sampledMetallic))
            return sampledMetallic;
        return saturate(metallic * sampledMetallic);
    }
    if(material.metallicTextureIndex == 0xFFFFFFFFu)
        return metallic;

    Texture2D<float4> metallicTexture = ResourceDescriptorHeap[
        NonUniformResourceIndex(material.metallicTextureIndex)];
    float sampledMetallic = RayConeSample(metallicTexture, materialSampler, uv, logFootprint).r;
    // Preserve invalid samples for the caller's zero-radiance fallback.
    if(!isfinite(sampledMetallic))
        return sampledMetallic;
    return saturate(metallic * sampledMetallic);
}

float3 ShadeGISecondaryEnvironmentOnly(GIPayload surface, float3 secondaryPosition)
{
    float normalLengthSquared = dot(surface.shadingNormal, surface.shadingNormal);

    if(!all(isfinite(secondaryPosition)) || !all(isfinite(surface.shadingNormal)) ||
       !all(isfinite(surface.uv)) || !isfinite(normalLengthSquared) || normalLengthSquared < 1.0e-8f)
    {
        return 0.0f;
    }

    float3 normal = normalize(surface.shadingNormal);

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount, materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(surface.materialIndex >= materialCount)
    {
        return 0.0f;
    }

    GPUMaterial material = materials[surface.materialIndex];
    // Every OpenPBR material has a diffuse lobe weighted by (1 - metalness) base_weight (Legacy RTGI is Lambertian).

    if(!all(isfinite(material.baseColor)) || !isfinite(material.metallic))
    {
        return 0.0f;
    }

    Texture2D<float4> materialTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.textureIndex)];
    float3 sampledColor = WorkingFromAsset(RayConeSample(materialTexture, materialSampler, surface.uv, surface.coneWidth).rgb);

    if(!all(isfinite(sampledColor)))
    {
        return 0.0f;
    }

    float3 diffuseColor = max(saturate(material.baseWeight) * material.baseColor * sampledColor, 0.0f);

    // P-13: a subsurface material's diffuse color is its front color.
    if(MaterialHasSubsurface(material))
    {
        float3 frontColor = MaterialSubsurfaceFrontColor(material, material.baseColor * sampledColor,
            MaterialSubsurfaceTexel(material, sampledColor, MaterialSubsurfaceTextureValue(material, materialSampler,
            surface.uv, surface.coneWidth)));
        diffuseColor = max(saturate(material.baseWeight) * frontColor, 0.0f);
    }

    {
        float effectiveMetallic = GISecondarySurfaceMetallic(material, surface.uv, surface.coneWidth);
        if(!isfinite(effectiveMetallic))
        {
            return 0.0f;
        }

        diffuseColor *= 1.0f - effectiveMetallic;
    }

    if(!all(isfinite(diffuseColor)) || !any(diffuseColor > 0.0f))
    {
        return 0.0f;
    }

    TextureCube<float4> diffuseIrradiance = ResourceDescriptorHeap[diffuseIrradianceIndex];
    float3 environmentIrradiance = diffuseIrradiance.SampleLevel(materialSampler, normal, 0.0f).rgb;
    float3 environmentRadiance = (diffuseColor / PI) * environmentIrradiance;

    if(!all(isfinite(environmentRadiance)))
    {
        environmentRadiance = 0.0f;
    }

    return environmentRadiance;
}

float3 SampleGICosineHemisphere(float3 normal, uint2 pixel, uint sampleIndex);

float3 SampleGIImportanceHemisphere(float3 normal, uint2 pixel, uint sample, out float irradianceWeight);

// incoming: the ray's direction to the hit (L3b's probe bias); zero leaves the probe volume out (the environment rays only).
float3 ShadeGISecondarySurface(GIPayload surface, float3 secondaryPosition, uint2 pixel, uint sampleIndex, float sourceMip = 0.0f,
    float3 incoming = 0.0f, float decalConeWidth = -1.0f)
{
    float normalLengthSquared = dot(surface.shadingNormal, surface.shadingNormal);

    if(!all(isfinite(secondaryPosition)) || !all(isfinite(surface.shadingNormal)) ||
       !all(isfinite(surface.uv)) || !isfinite(normalLengthSquared) || normalLengthSquared < 1.0e-8f)
    {
        return 0.0f;
    }

    float3 normal = normalize(surface.shadingNormal);

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount, materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(surface.materialIndex >= materialCount)
    {
        return 0.0f;
    }

    GPUMaterial material = materials[surface.materialIndex];
    // Every OpenPBR material has a diffuse lobe weighted by (1 - metalness) base_weight (Legacy RTGI is Lambertian).

    if(!all(isfinite(material.baseColor)) || !isfinite(material.metallic))
    {
        return 0.0f;
    }

    Texture2D<float4> materialTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.textureIndex)];
    float3 sampledColor = WorkingFromAsset(RayConeSample(materialTexture, materialSampler, surface.uv, surface.coneWidth).rgb);

    if(!all(isfinite(sampledColor)))
    {
        return 0.0f;
    }

    float3 albedo = material.baseColor * sampledColor;

    // P-13: a subsurface material's diffuse color is its front color.
    if(MaterialHasSubsurface(material))
    {
        albedo = MaterialSubsurfaceFrontColor(material, material.baseColor * sampledColor,
            MaterialSubsurfaceTexel(material, sampledColor, MaterialSubsurfaceTextureValue(material, materialSampler,
            surface.uv, surface.coneWidth)));
    }

    float effectiveMetallic = GISecondarySurfaceMetallic(material, surface.uv, surface.coneWidth);

    if(!isfinite(effectiveMetallic))
    {
        return 0.0f;
    }

    GIApplyDecals(surface, material, secondaryPosition, incoming, decalConeWidth, albedo, effectiveMetallic);
    float3 diffuseColor = max(saturate(material.baseWeight) * albedo, 0.0f) * (1.0f - effectiveMetallic);

    if(!all(isfinite(diffuseColor)) || !any(diffuseColor > 0.0f))
    {
        return 0.0f;
    }

    float3 environmentRadiance = 0.0f;
    // L3b: the probe volume's irradiance (sky and further bounces, occluded) replaces the four environment rays where it
    // covers the hit; the rays fill the rest (outside the volume, or before its probes are traced).
    float probeCoverage = 0.0f;

    if(probeDataIndex != 0xFFFFFFFFu && all(isfinite(incoming)) && dot(incoming, incoming) > 0.5f)
    {
        const float4 probes = ProbeVolumeIrradiance(probeDataIndex, materialSampler, secondaryPosition, normal, incoming);

        if(all(isfinite(probes)))
        {
            probeCoverage = probes.a;
            environmentRadiance = (diffuseColor / PI) * probes.rgb;
        }
    }

    if(probeCoverage < 1.0f)
    {
    float3 rayEnvironment = 0.0f;
    // Average four independently seeded secondary environment visibility samples.
    for(uint environmentSample = 0u; environmentSample < 4u; ++environmentSample)
    {
        uint environmentSampleIndex = sampleIndex ^ 0xD1B54A35u ^ (environmentSample * 0x9E3779B9u);
        float environmentWeight = PI;
        float3 environmentDirection = SampleGIImportanceHemisphere(normal, pixel, environmentSampleIndex, environmentWeight);
        RayDesc environmentRay;
        environmentRay.Origin = secondaryPosition + normalize(surface.worldNormal) * 0.001f;
        environmentRay.Direction = environmentDirection;
        environmentRay.TMin = 0.001f;
        environmentRay.TMax = 10000.0f;
        if(all(isfinite(environmentRay.Origin)) && all(isfinite(environmentDirection)))
        {
            GIVisibilityPayload environmentPayload;
            environmentPayload.visible = 0u;
            // Launched from raygen after the primary trace; hit group 1 (visibility: its any-hit only), miss record 1.
            TraceRay(scene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER,
                SHADOW_RAY_MASK, 1, HIT_GROUP_GEOMETRY_STRIDE, 1, environmentRay, environmentPayload);
            if(environmentPayload.visible != 0u)
            {
                // Lambertian BRDF times the sampler's cosine/PDF irradiance weight.
                rayEnvironment += (diffuseColor / PI) * environmentWeight * SampleGIEnvironment(environmentDirection, sourceMip);
            }
        }
    }
    environmentRadiance += rayEnvironment * 0.25f * (1.0f - probeCoverage);
    }

    if(!all(isfinite(environmentRadiance)))
    {
        environmentRadiance = 0.0f;
    }

    // Local lights use the same packed values and attenuation as deferred direct lighting.
    // Reject zero contributions before tracing; never truncate the accepted 64-light table.
    float normalBiasLengthSquared = dot(surface.worldNormal, surface.worldNormal);

    if(!all(isfinite(surface.worldNormal)) || !isfinite(normalBiasLengthSquared) ||
        normalBiasLengthSquared < 1.0e-8f)
    {
        return environmentRadiance;
    }

    float3 biasNormal = normalize(surface.worldNormal);
    float3 localRadiance = 0.0f;
    // L3: with shadow data the hit's Lights go through their shadow maps (no shadow rays).
    // L9: the point and spot Lights whose range reaches the hit's world grid cell (Metro's world-space Light clusters), the
    // brightest GIHitLightCount of them, through their shadow maps where they have one.
    static const uint GIHitLightCount = 32u;
    const bool shadowMaps = shadowDataIndex != ShadowDataNone;
    const uint2 cellLights = shadowMaps ? ShadowDataCellLights(shadowDataIndex, secondaryPosition) : uint2(0u, 0u);
    const uint localCount = shadowMaps ? min(cellLights.y, GIHitLightCount) : sceneLightCount;

    for(uint localIndex = 0u; localIndex < localCount; ++localIndex)
    {
        const uint lightIndex = shadowMaps ? ShadowDataCellLight(shadowDataIndex, cellLights, localIndex) : localIndex;

        if(lightIndex >= sceneLightCount)
        {
            continue;
        }

        GPULight localLight = SceneLightLoad(sceneLightBufferIndex, lightIndex);

        // The owner is exclusively in b1; non-owner Directionals remain direct-only.
        // Area lights (A4, AL7): Area Lights in the cell lists light the hit as a point and cosine lobe (no shadow map).
        if(localLight.type != SCENE_LIGHT_POINT && localLight.type != SCENE_LIGHT_SPOT && localLight.type != SCENE_LIGHT_AREA)
        {
            continue;
        }

        if(!any(localLight.radiance > 0.0f))
        {
            continue;
        }

        float3 directionToLocalLight;
        float3 incidence = EvaluateSceneLightIncidence(localLight, secondaryPosition, directionToLocalLight);
        float cosine = saturate(dot(normal, directionToLocalLight));

        if(!all(isfinite(incidence)) || !any(incidence > 0.0f) || cosine <= 0.0f ||
            dot(biasNormal, directionToLocalLight) <= 0.0f)
        {
            continue;
        }

        if(shadowMaps)
        {
            localRadiance += (diffuseColor / PI) * incidence * cosine * ShadowDataLocalVisibility(shadowDataIndex,
                materialSampler, lightIndex, localLight.position, secondaryPosition, biasNormal, 1u);
            continue;
        }

        // Recompute the segment from the biased origin so its endpoint is the light,
        // not a parallel ray that can overshoot it or miss a nearby blocker.
        RayDesc localRay;
        localRay.Origin = secondaryPosition + biasNormal * 0.001f;
        float3 segment = localLight.position - localRay.Origin;
        float segmentLength = length(segment);

        if(!isfinite(segmentLength) || segmentLength <= 0.002f)
        {
            continue;
        }

        localRay.Direction = segment / segmentLength;
        localRay.TMin = 0.001f;
        localRay.TMax = segmentLength - 0.001f;
        GIVisibilityPayload localVisibility;
        localVisibility.visible = 0u;
        TraceRay(scene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER,
            SHADOW_RAY_MASK, 1, HIT_GROUP_GEOMETRY_STRIDE, 1, localRay, localVisibility);
        localRadiance += (diffuseColor / PI) * incidence * cosine * float(localVisibility.visible);
    }

    environmentRadiance += localRadiance;

    // Invalid or back-facing directional lighting must not suppress environment/local diffuse.
    float lightLengthSquared = dot(lightConstants.lightDirection, lightConstants.lightDirection);

    if(!all(isfinite(lightConstants.lightDirection)) || !isfinite(lightLengthSquared) || lightLengthSquared < 1.0e-8f ||
       !all(isfinite(lightConstants.lightColor)) || !isfinite(lightConstants.lightIntensity) ||
       lightConstants.lightIntensity <= 0.0f)
    {
        return environmentRadiance;
    }

    float3 directionToLight = normalize(-lightConstants.lightDirection);
    float NdotL = saturate(dot(normal, directionToLight));

    if(NdotL <= 0.0f)
    {
        return environmentRadiance;
    }

    // L3: the sun's cascades when this frame has them (ray-traced sun shadows, the High setting, keep the ray).
    if(shadowMaps && ShadowDataHeader(shadowDataIndex).x != 0u)
    {
        return environmentRadiance + (diffuseColor / PI) * max(lightConstants.lightColor, 0.0f) *
            lightConstants.lightIntensity * NdotL * ShadowDataSunVisibility(shadowDataIndex, materialSampler,
            secondaryPosition, biasNormal, directionToLight);
    }

    RayDesc visibilityRay;
    visibilityRay.Origin = secondaryPosition + normalize(surface.worldNormal) * 0.001f;
    visibilityRay.Direction = directionToLight;
    visibilityRay.TMin = 0.001f;
    visibilityRay.TMax = 10000.0f;
    GIVisibilityPayload visibilityPayload;
    visibilityPayload.visible = 0u; // A hit leaves this unchanged because closest-hit is skipped.
    // Hit group 1 (visibility: its any-hit only), visibility miss record 1.
    TraceRay(scene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER,
        SHADOW_RAY_MASK, 1, HIT_GROUP_GEOMETRY_STRIDE, 1, visibilityRay, visibilityPayload);

    return environmentRadiance + (diffuseColor / PI) * max(lightConstants.lightColor, 0.0f) *
        lightConstants.lightIntensity * NdotL * float(visibilityPayload.visible);
}

// L3: what a hit surface emits towards the ray (the emissive materials Ray Tracing's GI ignored before), at a low mip.
float3 GIHitEmission(GIPayload surface)
{
    if(!(emissionScale > 0.0f))
    {
        return 0.0f;
    }

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount, materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(surface.materialIndex >= materialCount || !all(isfinite(surface.uv)))
    {
        return 0.0f;
    }

    const float3 emission = MaterialEmission(materials[surface.materialIndex], materialSampler, surface.uv, surface.coneWidth) *
        emissionScale;
    return all(isfinite(emission)) ? max(emission, 0.0f) : 0.0f;
}

uint GIHash(uint value)
{
    // Match the reflection shader's 32-bit MurmurHash3 finalizer.
    value ^= value >> 16u;
    value *= 0x85EBCA6Bu;
    value ^= value >> 13u;
    value *= 0xC2B2AE35u;
    value ^= value >> 16u;
    return value;
}

float3 SampleGICosineHemisphere(float3 normal, uint2 pixel, uint sampleIndex)
{
    uint seed = GIHash(
        GIHash(pixel.x ^ 0xA511E9B3u) ^
        GIHash(pixel.y ^ 0x63D83595u) ^
        GIHash(sampleIndex ^ 0x369DEA0Fu));
    // Distinct salts decorrelate dimensions; the upper 24 bits map to [0, 1).
    float u1 = float(GIHash(seed ^ 0xA24BAED5u) >> 8u) * (1.0f / 16777216.0f);
    float u2 = float(GIHash(seed ^ 0x9FB21C65u) >> 8u) * (1.0f / 16777216.0f);

    float r = sqrt(u1);
    float phi = 6.28318530718f * u2;
    float3 localDirection = float3(
        r * cos(phi),
        r * sin(phi),
        sqrt(max(0.0f, 1.0f - u1)));

    // Use the reflection shader's helper-axis switch to avoid parallel vectors.
    float3 tangent = normalize(abs(normal.z) < 0.999f
        ? cross(float3(0.0f, 0.0f, 1.0f), normal)
        : cross(float3(0.0f, 1.0f, 0.0f), normal));
    float3 bitangent = cross(normal, tangent);
    return normalize(tangent * localDirection.x + bitangent * localDirection.y +
        normal * localDirection.z);
}

#include "GIImportanceSampling.hlsli"

float CalculateGIReferenceSourceMip(
    Texture2D<float4> sourceTexture,
    float3 sampleDirection,
    float pdf,
    uint sampleCount)
{
    uint sourceWidth;
    uint sourceHeight;
    uint sourceMipCount;

    sourceTexture.GetDimensions(
        0,
        sourceWidth,
        sourceHeight,
        sourceMipCount
    );

    float sampleSolidAngle =
        1.0f /
        max(
            float(sampleCount) * pdf,
            0.000001f
        );

    float cosLatitude =
        sqrt(
            max(
                1.0f -
                sampleDirection.y *
                sampleDirection.y,
                0.000001f
            )
        );

    float longitudeStep =
        (2.0f * PI) /
        float(sourceWidth);

    float latitudeStep =
        PI /
        float(sourceHeight);

    float texelSolidAngle =
        longitudeStep *
        latitudeStep *
        cosLatitude;

    float sourceMip =
        0.5f *
        log2(
            sampleSolidAngle /
            max(
                texelSolidAngle,
                1.0e-12f
            )
        );

    return clamp(
        sourceMip,
        0.0f,
        float(sourceMipCount - 1)
    );
}

float3 SampleGIEnvironmentReference4096(float3 normal)
{
    const uint sampleCount = 4096u;
    Texture2D<float4> sourceTexture = ResourceDescriptorHeap[environmentIndex];
    // Match the convolution's basis, Hammersley sequence, and source-mip filtering.
    float3 up = abs(normal.y) < 0.999f
        ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
    float3 tangent = normalize(cross(up, normal));
    float3 bitangent = cross(normal, tangent);
    float3 radianceSum = 0.0f;
    [loop]
    for(uint i = 0u; i < sampleCount; ++i)
    {
        float2 xi = float2(float(i) / float(sampleCount),
            float(reversebits(i)) * 2.3283064365386963e-10f);
        float r = sqrt(xi.x);
        float phi = 2.0f * PI * xi.y;
        float3 localDirection = float3(r * cos(phi), r * sin(phi),
            sqrt(max(0.0f, 1.0f - xi.x)));
        float3 direction = normalize(tangent * localDirection.x +
            bitangent * localDirection.y + normal * localDirection.z);
        float pdf = saturate(dot(normal, direction)) / PI;
        float sourceMip = CalculateGIReferenceSourceMip(sourceTexture, direction, pdf, sampleCount);
        float2 environmentUV = DirectionToEquirectangularUV(direction);
        radianceSum += sourceTexture.SampleLevel(environmentSampler, environmentUV, sourceMip).rgb;
    }
    return radianceSum / float(sampleCount);
}


[shader("raygeneration")]
void GIRayGeneration()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    const uint2 gbufferPixel = min(
        pixel * 2u,
        fullResolution - 1u);

    giTexture[pixel] = float4(0.0f, 0.0f, 0.0f, 1.0f);
    hitDistanceTexture[pixel] = -2.0f;

    if(aoOutputIndex != 0xFFFFFFFFu)
    {
        RWTexture2D<float> aoOutput = ResourceDescriptorHeap[aoOutputIndex];
        aoOutput[pixel] = 1.0f;
    }

    Texture2D<float> depthTexture = ResourceDescriptorHeap[depthIndex];
    Texture2D<float4> surfaceTexture = ResourceDescriptorHeap[surfaceIndex];

    const float depth = depthTexture.Load(int3(gbufferPixel, 0));

    if(!SceneDepthIsSurface(depth))
    {
        return;
    }

    // Match reflection/shadow reconstruction: pixel centers, flipped NDC Y,
    // D3D depth in [0, 1], and a row-major matrix multiplying a column vector.
    const float2 uv = (float2(gbufferPixel) + 0.5f) / float2(fullResolution);
    const float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    float4 worldPosition = mul(inverseViewProjection, float4(ndc, depth, 1.0f));

    if(!all(isfinite(worldPosition)) || abs(worldPosition.w) < 1.0e-8f)
    {
        return;
    }

    worldPosition /= worldPosition.w;

    if(!all(isfinite(worldPosition)))
    {
        return;
    }

    // Surface RGB already stores a world-space normal, without remapping.
    const float3 surfaceNormal = surfaceTexture.Load(int3(gbufferPixel, 0)).rgb;
    const float normalLengthSquared = dot(surfaceNormal, surfaceNormal);

    if(!all(isfinite(surfaceNormal)) || !isfinite(normalLengthSquared) ||
       normalLengthSquared < 1.0e-8f)
    {
        return;
    }

    const float3 normal = normalize(surfaceNormal);

    Texture2D<float4> geometricNormalTexture = ResourceDescriptorHeap[geometricNormalIndex];
    const float3 geometricNormalValue = geometricNormalTexture.Load(int3(gbufferPixel, 0)).rgb;
    const float geometricNormalLengthSquared = dot(geometricNormalValue, geometricNormalValue);

    if(!all(isfinite(geometricNormalValue)) || !isfinite(geometricNormalLengthSquared) ||
       geometricNormalLengthSquared < 1.0e-8f)
    {
        return;
    }

    const float3 geometricNormal = normalize(geometricNormalValue);
    // A parallax pixel's depth is the relief's, under the mesh: its stored lift takes the origin back to the mesh
    // surface, or the mesh's own triangle would block every ray. 0 for every other pixel.
    const float surfaceLift = PrimarySurfaceStoredLift(gbufferPixel, fullResolution, depth, worldPosition.xyz,
        geometricNormalValue, inverseViewProjection);

    RayDesc ray;
    ray.Origin = worldPosition.xyz + geometricNormal * (0.001f + surfaceLift);
    float irradianceWeight;
    ray.Direction = SampleGIImportanceHemisphere(normal, pixel, frameIndex, irradianceWeight);
    ray.TMin = 0.001f;
    ray.TMax = 60.0f;

    GIPayload payload = (GIPayload)0;
    payload.hitDistance = -2.0f;
    // Phase D: the camera pixel's cone at the G-buffer point (its width there; this pass traces at half resolution, but the
    // surface was seen through a full-resolution pixel), widened by the cosine lobe the GI ray samples.
    {
        const float4 nearPoint = mul(inverseViewProjection, float4(ndc, SCENE_DEPTH_NEAR, 1.0f));
        const float4 farPoint = mul(inverseViewProjection, float4(ndc, SCENE_DEPTH_FAR, 1.0f));
        const float3 near = nearPoint.xyz / nearPoint.w;
        const float3 far = farPoint.xyz / farPoint.w;
        // The camera end of the view ray (reversed or not): the nearer end to the surface.
        const float distance = min(length(worldPosition.xyz - near), length(worldPosition.xyz - far));
        const float pixelAngle = RayConeCameraPixelAngle(inverseViewProjection, fullResolution, worldPosition.xyz - near);
        RayCone cone = RayConeFromCamera(distance, pixelAngle);
        cone = RayConeScatter(cone, 0.0f, 0.0f, 1.0f);
        payload.coneWidth = cone.width;
        payload.coneSpread = cone.spread;
    }

    // The cone at the ray's origin (the hit replaces payload.coneWidth with its UV footprint), for decals at the hit.
    const float originConeWidth = payload.coneWidth;
    const float originConeSpread = payload.coneSpread;

    // Keep tracing in ray generation so later iterative bounces need no recursion.
    TraceRay(scene, RAY_FLAG_NONE, SCENE_RAY_MASK, 0, HIT_GROUP_GEOMETRY_STRIDE, 0, ray, payload);

    hitDistanceTexture[pixel] = payload.hitDistance;
    // L3c (R-25, Metro): ambient obscurance from this ray, replacing the separate RTAO ray. A hit nearer than the radius
    // occludes in proportion to its nearness; the ray's cos/pdf weight over PI keeps it an unbiased cosine-weighted estimate
    // (the AO chain's temporal and spatial filters average it; it can exceed 1 where the environment sampler drew the ray).
    if(aoOutputIndex != 0xFFFFFFFFu && (payload.hitDistance > 0.0f || payload.hitDistance == -1.0f))
    {
        const float obscurance = payload.hitDistance > 0.0f ? saturate(payload.hitDistance / max(aoRadius, 1.0e-3f)) : 1.0f;
        const float weight = isfinite(irradianceWeight) ? irradianceWeight / PI : 1.0f;
        RWTexture2D<float> aoOutput = ResourceDescriptorHeap[aoOutputIndex];
        aoOutput[pixel] = min(obscurance * weight, 2.0f);
    }
    // Trace unblurred source radiance; the CDF uses this same HDRI.
    const float diffuseSourceMip = 0.0f;
    float3 environmentRadiance = SampleGIEnvironment(ray.Direction, diffuseSourceMip);
    float3 tracedRadiance = 0.0f;
    if(payload.hitDistance > 0.0f)
    {
        float3 secondaryPosition = ray.Origin + ray.Direction * payload.hitDistance;
        const float decalConeWidth = originConeWidth >= 0.0f && isfinite(originConeWidth) && isfinite(originConeSpread) ?
            max(originConeWidth + originConeSpread * payload.hitDistance, 0.0f) : -1.0f;
        g_giDecalEmission = float3(0.0f, 0.0f, 0.0f);
        const float3 shadedRadiance = ShadeGISecondarySurface(payload, secondaryPosition, pixel, frameIndex, diffuseSourceMip,
            ray.Direction, decalConeWidth);
        // p5-emissive-lights: the hit's emissive decals glow with its own emission (and share its cap below).
        float3 hitEmission = GIHitEmission(payload) + (emissionScale > 0.0f ? g_giDecalEmission * emissionScale : 0.0f);

        // L3: one ray rarely finds a small bright emitter (a neon sign), and the denoiser leaves those as sparkles. Where the
        // probe volume covers the pixel, a hit's emission is capped at a multiple of the mean radiance the probes see there
        // (which includes the emitters' glow, averaged over 64 rays a probe); a lasting glow still comes through the probes.
        if(any(hitEmission > 0.0f) && probeDataIndex != 0xFFFFFFFFu)
        {
            const float4 probes = ProbeVolumeIrradiance(probeDataIndex, materialSampler, worldPosition.xyz, normal,
                ray.Direction);

            if(all(isfinite(probes)) && probes.a > 0.0f)
            {
                const float cap = 4.0f * dot(probes.rgb, WorkingLuminanceWeights) / PI + 1.0e-4f;
                const float luminance = dot(hitEmission, WorkingLuminanceWeights);
                const float capped = luminance > cap ? cap / luminance : 1.0f;
                hitEmission *= lerp(1.0f, capped, probes.a);
            }
        }

        tracedRadiance = shadedRadiance + hitEmission;
    }
    else if(payload.hitDistance == -1.0f)
    {
        tracedRadiance = environmentRadiance;
    }

    // Accumulate absolute irradiance, avoiding stochastic baseline cancellation and its clamp bias.
    float3 irradiance = irradianceWeight * tracedRadiance;
    if(all(isfinite(irradiance)))
    {
        giTexture[pixel] = float4(clamp(irradiance, 0.0f, 65504.0f), 1.0f);
    }

}


// Masked materials: the alpha test (MaterialAlphaTest.hlsli); only instances traced as non-opaque run it.
[shader("anyhit")]
void GIAnyHit(
    inout GIPayload payload,
    BuiltInTriangleIntersectionAttributes attributes)
{
    // Phase D: the alpha test's mip from the GI ray's cone.
    g_visibilityCone.width = payload.coneWidth;
    g_visibilityCone.spread = payload.coneSpread;
    MATERIAL_ALPHA_TEST_ANY_HIT(instanceDataIndex, materialBufferIndex, attributes)
}

// Masked materials: the alpha test (MaterialAlphaTest.hlsli); only instances traced as non-opaque run it.
[shader("anyhit")]
void GIVisibilityAnyHit(
    inout GIVisibilityPayload payload,
    BuiltInTriangleIntersectionAttributes attributes)
{
    MATERIAL_ALPHA_TEST_ANY_HIT_SHADOW(instanceDataIndex, materialBufferIndex, attributes)
}

[shader("miss")]
void GIVisibilityMiss(inout GIVisibilityPayload payload)
{
    payload.visible = 1u;
}

[shader("miss")]
void GIMiss(inout GIPayload payload)
{
    payload.hitDistance = -1.0f;
}

[shader("closesthit")]
void GIClosestHit(
    inout GIPayload payload,
    BuiltInTriangleIntersectionAttributes attributes)
{
    payload.hitDistance =
        RayTCurrent();

    StructuredBuffer<RayTracingInstanceData>
        instanceDataBuffer =
            ResourceDescriptorHeap[
                instanceDataIndex
            ];

    RayTracingInstanceData instanceData =
        instanceDataBuffer[
            InstanceID()
        ];

    instanceData.materialIndex = ResolveHitMaterial(instanceData, HIT_TRIANGLE_INDEX());

    ByteAddressBuffer vertexBuffer =
        ResourceDescriptorHeap[
            NonUniformResourceIndex(
                instanceData.vertexBufferIndex
            )
        ];

    uint vertexIndex0;
    uint vertexIndex1;
    uint vertexIndex2;

    GetTriangleVertexIndices(
        instanceData,
        HIT_TRIANGLE_INDEX(),
        vertexIndex0,
        vertexIndex1,
        vertexIndex2
    );

    float barycentric0 =
        1.0f -
        attributes.barycentrics.x -
        attributes.barycentrics.y;

    float barycentric1 =
        attributes.barycentrics.x;

    float barycentric2 =
        attributes.barycentrics.y;

    float2 uv0 =
        LoadVertexUV(
            vertexBuffer,
            vertexIndex0,
            instanceData.vertexStride,
            instanceData.uvOffset
        );

    float2 uv1 =
        LoadVertexUV(
            vertexBuffer,
            vertexIndex1,
            instanceData.vertexStride,
            instanceData.uvOffset
        );

    float2 uv2 =
        LoadVertexUV(
            vertexBuffer,
            vertexIndex2,
            instanceData.vertexStride,
            instanceData.uvOffset
        );

    float2 hitUV =
        uv0 * barycentric0 +
        uv1 * barycentric1 +
        uv2 * barycentric2;

    float3 normal0 =
        LoadVertexNormal(
            vertexBuffer,
            vertexIndex0,
            instanceData.vertexStride,
            instanceData.normalOffset
        );

    float3 normal1 =
        LoadVertexNormal(
            vertexBuffer,
            vertexIndex1,
            instanceData.vertexStride,
            instanceData.normalOffset
        );

    float3 normal2 =
        LoadVertexNormal(
            vertexBuffer,
            vertexIndex2,
            instanceData.vertexStride,
            instanceData.normalOffset
        );

    float3 objectNormal =
        normalize(
            normal0 * barycentric0 +
            normal1 * barycentric1 +
            normal2 * barycentric2
        );

    float3 worldNormal =
        normalize(mul(objectNormal, (float3x3)WorldToObject3x4()));

    float3 shadingNormal = worldNormal;
    StructuredBuffer<GPUMaterial> materialBuffer =
        ResourceDescriptorHeap[materialBufferIndex];
    GPUMaterial material = materialBuffer[instanceData.materialIndex];
    // The material's texture coordinate transform (MaterialUV): the normal map and every read of payload.uv.
    hitUV = MaterialUV(material, hitUV);
    // Phase D: the hit's log2 UV footprint from the ray's cone and this triangle's UV density (MaterialUV's scale included).
    float hitLogFootprint = RAY_CONE_LEVEL_ZERO;
    {
        RayCone cone;
        cone.width = payload.coneWidth;
        cone.spread = payload.coneSpread;

        if(RayConeValid(cone))
        {
            const float3 position0 = asfloat(vertexBuffer.Load3(vertexIndex0 * instanceData.vertexStride));
            const float3 position1 = asfloat(vertexBuffer.Load3(vertexIndex1 * instanceData.vertexStride));
            const float3 position2 = asfloat(vertexBuffer.Load3(vertexIndex2 * instanceData.vertexStride));
            const float3 edge1 = mul((float3x3)ObjectToWorld3x4(), position1 - position0);
            const float3 edge2 = mul((float3x3)ObjectToWorld3x4(), position2 - position0);
            hitLogFootprint = RayConeTriangleLogFootprint(RayConeWidthAt(cone, RayTCurrent()), edge1, edge2,
                MaterialUVVector(material, uv1 - uv0), MaterialUVVector(material, uv2 - uv0), WorldRayDirection());
        }
    }
    payload.coneWidth = hitLogFootprint;
    // Memory expansion phase E: the material's footprint at this hit (MipFeedback.hlsli).
    MipFeedbackRecordHit(instanceData.materialIndex, RayConeLevelZero(hitLogFootprint) ? 1000.0f : hitLogFootprint);
    if(material.normalTextureIndex != 0xFFFFFFFFu && instanceData.tangentOffset != 0xFFFFFFFFu)
    {
        float4 objectTangent =
            LoadVertexTangent(vertexBuffer, vertexIndex0, instanceData.vertexStride, instanceData.tangentOffset) * barycentric0 +
            LoadVertexTangent(vertexBuffer, vertexIndex1, instanceData.vertexStride, instanceData.tangentOffset) * barycentric1 +
            LoadVertexTangent(vertexBuffer, vertexIndex2, instanceData.vertexStride, instanceData.tangentOffset) * barycentric2;
        // Surface directions follow object-to-world; normals above use its inverse transpose.
        float3 tangent = mul((float3x3)ObjectToWorld3x4(), objectTangent.xyz);
        tangent -= worldNormal * dot(worldNormal, tangent);
        float tangentLengthSquared = dot(tangent, tangent);
        // A reflected instance reverses the cross-product frame orientation.
        float instanceDeterminant = determinant((float3x3)ObjectToWorld3x4());
        float handedness = objectTangent.w * (instanceDeterminant < 0.0f ? -1.0f : 1.0f);
        Texture2D<float4> normalTexture =
            ResourceDescriptorHeap[NonUniformResourceIndex(material.normalTextureIndex)];
        float2 normalXY = RayConeSample(normalTexture, materialSampler, hitUV, hitLogFootprint).rg * 2.0f - 1.0f;
        float normalZ = sqrt(saturate(1.0f - dot(normalXY, normalXY)));
        float3 sampledNormal = float3(normalXY, normalZ);
        float sampledLengthSquared = dot(sampledNormal, sampledNormal);
        if(all(isfinite(worldNormal)) && all(isfinite(tangent)) &&
           isfinite(tangentLengthSquared) && tangentLengthSquared > 1.0e-8f &&
           all(isfinite(sampledNormal)) && isfinite(sampledLengthSquared) &&
           sampledLengthSquared > 1.0e-8f && isfinite(handedness) && abs(handedness) > 1.0e-8f &&
           isfinite(instanceDeterminant) && instanceDeterminant != 0.0f)
        {
            sampledNormal = normalize(sampledNormal);
            float3 T = normalize(tangent);
            float3 B = cross(worldNormal, T) * handedness;
            float3 worldMappedNormal = T * sampledNormal.x + B * sampledNormal.y + worldNormal * sampledNormal.z;
            float mappedLengthSquared = dot(worldMappedNormal, worldMappedNormal);

            if(all(isfinite(B)) && all(isfinite(worldMappedNormal)) &&
               isfinite(mappedLengthSquared) && mappedLengthSquared > 1.0e-8f)
            {
                shadingNormal = normalize(worldMappedNormal);
            }
        }
    }

    payload.worldNormal = worldNormal;
    payload.shadingNormal = shadingNormal;
    payload.uv = hitUV;
    payload.materialIndex = instanceData.materialIndex;
}
