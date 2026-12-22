#ifndef ENGINE_PROBE_HIT_SHADING
#define ENGINE_PROBE_HIT_SHADING

// The cheap shading of a ray hit that the probe volume (ProbeVolume.hlsl CSProbeTrace) and the haze light cache (HazeVisibility.hlsl)
// share: the triangle's normal, the material's average color and emission (its textures' last mip), and the light of the sun (through
// its cascades) and of the shadowed table Lights (through the atlas). The further bounces are the caller's (ProbeVolumeIrradiance).
#include "MaterialAlphaTest.hlsli"
#include "SceneLights.hlsli"
#include "SceneRayMask.hlsli"
#include "ShadowData.hlsli"

// The hit triangle's geometric normal (world space, its front side); against the ray for a degenerate triangle.
float3 ProbeHitNormal(RayTracingInstanceData instance, uint primitive, float3x3 worldToObject, float3 direction)
{
    uint3 indices = uint3(primitive * 3u, primitive * 3u + 1u, primitive * 3u + 2u);

    if(instance.indexed != 0u)
    {
        ByteAddressBuffer indexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.indexBufferIndex)];
        indices = indexBuffer.Load3(primitive * 3u * 4u);
    }

    ByteAddressBuffer vertexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vertexBufferIndex)];
    const float3 position0 = asfloat(vertexBuffer.Load3(indices.x * instance.vertexStride));
    const float3 position1 = asfloat(vertexBuffer.Load3(indices.y * instance.vertexStride));
    const float3 position2 = asfloat(vertexBuffer.Load3(indices.z * instance.vertexStride));
    const float3 normal = mul(cross(position1 - position0, position2 - position0), worldToObject);
    const float lengthSquared = dot(normal, normal);
    return lengthSquared > 1.0e-30f && isfinite(lengthSquared) ? normal * rsqrt(lengthSquared) : -direction;
}

// The material's average diffuse color and emission.
void ProbeHitMaterial(StructuredBuffer<GPUMaterial> materials, uint materialCount, uint hitMaterial, SamplerState materialSampler,
    float emissionScale, out float3 albedo, out float3 emission)
{
    albedo = 0.5f;
    emission = 0.0f;

    if(hitMaterial < materialCount)
    {
        const GPUMaterial material = materials[hitMaterial];
        float3 average = 1.0f;

        if(material.textureIndex != 0xFFFFFFFFu)
        {
            // The texture's last mip: its average color (Metro shades GI hits with a per-object average, no texture).
            Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(material.textureIndex)];
            average = WorkingFromAsset(texture.SampleLevel(materialSampler, float2(0.5f, 0.5f), 16.0f).rgb);
        }

        albedo = saturate(material.baseWeight) * saturate(material.baseColor * average) * (1.0f - saturate(material.metallic));
        emission = MaterialEmission(material, materialSampler, float2(0.5f, 0.5f), 16.0f) * emissionScale;
        albedo = all(isfinite(albedo)) ? albedo : 0.0f;
        emission = all(isfinite(emission)) ? max(emission, 0.0f) : 0.0f;
    }
}

// The direct irradiance at the hit: the sun through its cascades, the shadowed Lights through the atlas.
float3 ProbeHitLightIrradiance(RaytracingAccelerationStructure hitScene, SamplerState linearClampSampler, uint shadowData, uint instances,
    uint materials, uint lightBuffer, uint lights, float3 directionToSun, float3 sun, float3 position, float3 normal)
{
    float3 irradiance = 0.0f;
    const float sunCosine = saturate(dot(normal, directionToSun));

    if(sunCosine > 0.0f && any(sun > 0.0f))
    {
        float visibility;

        if(ShadowDataHeader(shadowData).x != 0u)
        {
            visibility = ShadowDataSunVisibility(shadowData, linearClampSampler, position, normal, directionToSun);
        }
        else
        {
            // No cascades this frame (ray-traced sun shadows, the High setting): one shadow ray.
            RayDesc shadowRay;
            shadowRay.Origin = position + normal * 0.01f;
            shadowRay.Direction = directionToSun;
            shadowRay.TMin = 0.0f;
            shadowRay.TMax = 1.0e5f;
            RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> shadowQuery;
            shadowQuery.TraceRayInline(hitScene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, SHADOW_RAY_MASK, shadowRay);
            MATERIAL_ALPHA_TEST_PROCEED_SHADOW(shadowQuery, instances, materials)
            visibility = shadowQuery.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 0.0f : 1.0f;
        }

        irradiance += sun * sunCosine * visibility;
    }

    // L9: the point and spot Lights whose range reaches the hit's world grid cell (through their maps where they have one).
    const uint2 cellLights = ShadowDataCellLights(shadowData, position);

    for(uint shadowed = 0u; shadowed < cellLights.y; ++shadowed)
    {
        const uint lightIndex = ShadowDataCellLight(shadowData, cellLights, shadowed);

        if(lightIndex >= lights)
        {
            continue;
        }

        const GPULight light = SceneLightLoad(lightBuffer, lightIndex);
        float3 toLight;
        const float3 incidence = EvaluateSceneLightIncidence(light, position, toLight);
        const float cosine = saturate(dot(normal, toLight));

        if(cosine > 0.0f && all(isfinite(incidence)) && any(incidence > 0.0f))
        {
            irradiance += incidence * cosine * ShadowDataLocalVisibility(shadowData, linearClampSampler, lightIndex,
                light.position, position, normal, 1u);
        }
    }

    return irradiance;
}

#endif
