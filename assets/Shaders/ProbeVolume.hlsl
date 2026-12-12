// Ray Tracing mode L3b: the probe volume's update (ProbeVolume.hlsli for the layout and the readers).
// CSProbeTrace: one group per probe updated this frame, one ray per thread in a spherical Fibonacci set rotated every frame.
//   A hit is shaded cheaply, as Metro Exodus Enhanced shades its GI hits: the material's average colour (its texture's last
//   mip), the sun through its cascades and the atlas's shadowed Lights (ShadowData.hlsli, no shadow rays), the previous
//   frame's probes for the further bounces, and its average emission. A miss takes the sky. Writes radiance and distance.
// CSProbeBlend: the same group per probe blends its rays into the probe's irradiance and distance texels with hysteresis,
//   restarting a slot that the moving grid handed a new probe, then copies the octahedral borders.
#include "MaterialAlphaTest.hlsli"
#include "SceneLights.hlsli"
#include "SceneRayMask.hlsli"
#include "ShadowData.hlsli"
#include "ProbeVolume.hlsli"

static const uint ProbeRays = 64u;

cbuffer ProbeUpdateConstants : register(b0)
{
    int3 updateGridMin;
    float updateSpacing;
    uint3 updateCounts;
    uint updateFrame;
    // The frame's random rotation of the ray set (rows).
    float4 rotationRow0;
    float4 rotationRow1;
    float4 rotationRow2;
    float3 sunDirectionToLight;
    uint shadowDataIndex;
    float3 sunRadiance;
    uint lightBufferIndex;
    uint lightCount;
    uint instanceDataIndex;
    uint materialBufferIndex;
    uint environmentIndex;
    uint probeDataIndex;
    uint rayBufferIndex;
    uint irradianceUavIndex;
    uint depthUavIndex;
    uint coordUavIndex;
    uint updateStride;
    uint updateOffset;
    float emissionScale;
    float hysteresis;
    float maxDistance;
    float environmentMip;
    uint updateGeneration;
};

RaytracingAccelerationStructure probeScene : register(t0);
SamplerState probeLinearClamp : register(s0);
SamplerState probeMaterialSampler : register(s1);

groupshared float4 g_rays[ProbeRays];
groupshared float3 g_irradiance[ProbeIrradianceInterior * ProbeIrradianceInterior];
groupshared float2 g_depth[ProbeDepthInterior * ProbeDepthInterior];

// The slot this group updates (every updateStride-th slot, starting at updateOffset) and the probe it holds this frame.
void ProbeForGroup(uint group, out uint3 slot, out uint slotIndex, out int3 world)
{
    slotIndex = group * updateStride + updateOffset;
    slot = uint3(slotIndex % updateCounts.x, (slotIndex / updateCounts.x) % updateCounts.y,
        slotIndex / (updateCounts.x * updateCounts.y));
    const int3 count = int3(updateCounts);
    world = updateGridMin + ((int3(slot) - updateGridMin) % count + count) % count;
}

float3 ProbeRayDirection(uint index)
{
    // Spherical Fibonacci, then the frame's rotation.
    const float golden = 1.6180339887f;
    const float phi = 2.0f * PI * frac(float(index) / golden);
    const float cosTheta = 1.0f - (2.0f * float(index) + 1.0f) / float(ProbeRays);
    const float sinTheta = sqrt(saturate(1.0f - cosTheta * cosTheta));
    const float3 direction = float3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);
    return normalize(float3(dot(rotationRow0.xyz, direction), dot(rotationRow1.xyz, direction),
        dot(rotationRow2.xyz, direction)));
}

float3 ProbeSky(float3 direction)
{
    if(environmentIndex == 0xFFFFFFFFu)
    {
        return 0.0f;
    }

    Texture2D<float4> environment = ResourceDescriptorHeap[environmentIndex];
    const float3 radiance = environment.SampleLevel(probeLinearClamp, DirectionToEquirectangularUV(direction),
        environmentMip).rgb;
    return all(isfinite(radiance)) ? max(radiance, 0.0f) : 0.0f;
}

// The radiance a probe ray brings back: x = radiance, w = hit distance (negative for a back face, a large value for a miss).
float4 ProbeTrace(float3 origin, float3 direction)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0f;
    ray.TMax = 1.0e5f;
    RayQuery<RAY_FLAG_NONE> query;
    query.TraceRayInline(probeScene, RAY_FLAG_NONE, SCENE_RAY_MASK, ray);
    MATERIAL_ALPHA_TEST_PROCEED(query, instanceDataIndex, materialBufferIndex)

    if(query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        return float4(ProbeSky(direction), 1.0e27f);
    }

    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
    const RayTracingInstanceData instance = instances[query.CommittedInstanceID()];
    const uint primitive = COMMITTED_TRIANGLE_INDEX(query);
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
    float3 normal = mul(cross(position1 - position0, position2 - position0), (float3x3)query.CommittedWorldToObject3x4());
    const float lengthSquared = dot(normal, normal);
    normal = lengthSquared > 1.0e-30f && isfinite(lengthSquared) ? normal * rsqrt(lengthSquared) : -direction;
    const float distance = query.CommittedRayT();
    const bool backFace = dot(normal, direction) > 0.0f;
    const uint hitMaterial = ResolveHitMaterial(instance, primitive);

    // Back faces (the probe sits inside geometry, or sees the inside of a closed mesh): no light, a short distance, so the
    // moments push the probe's weight down behind it (RTXGI).
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(backFace)
    {
        const bool twoSided = hitMaterial < materialCount &&
            (materials[hitMaterial].opacityFlags & GPU_MATERIAL_OPACITY_TWO_SIDED) != 0u;

        if(!twoSided)
        {
            return float4(0.0f, 0.0f, 0.0f, -distance * 0.2f);
        }

        normal = -normal;
    }

    const float3 position = origin + direction * distance;
    float3 albedo = 0.5f;
    float3 emission = 0.0f;

    if(hitMaterial < materialCount)
    {
        const GPUMaterial material = materials[hitMaterial];
        float3 average = 1.0f;

        if(material.textureIndex != 0xFFFFFFFFu)
        {
            // The texture's last mip: its average colour (Metro shades GI hits with a per-object average, no texture).
            Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(material.textureIndex)];
            average = texture.SampleLevel(probeMaterialSampler, float2(0.5f, 0.5f), 16.0f).rgb;
        }

        albedo = saturate(material.baseWeight) * saturate(material.baseColor * average) * (1.0f - saturate(material.metallic));
        emission = MaterialEmission(material, probeMaterialSampler, float2(0.5f, 0.5f), 16.0f) * emissionScale;
        albedo = all(isfinite(albedo)) ? albedo : 0.0f;
        emission = all(isfinite(emission)) ? max(emission, 0.0f) : 0.0f;
    }

    // Direct light: the sun through its cascades, the shadowed Lights through the atlas.
    float3 irradiance = 0.0f;
    const float sunCosine = saturate(dot(normal, sunDirectionToLight));

    if(sunCosine > 0.0f && any(sunRadiance > 0.0f))
    {
        float visibility;

        if(ShadowDataHeader(shadowDataIndex).x != 0u)
        {
            visibility = ShadowDataSunVisibility(shadowDataIndex, probeLinearClamp, position, normal, sunDirectionToLight);
        }
        else
        {
            // No cascades this frame (ray-traced sun shadows, the High setting): one shadow ray.
            RayDesc shadowRay;
            shadowRay.Origin = position + normal * 0.01f;
            shadowRay.Direction = sunDirectionToLight;
            shadowRay.TMin = 0.0f;
            shadowRay.TMax = 1.0e5f;
            RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> shadowQuery;
            shadowQuery.TraceRayInline(probeScene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, SHADOW_RAY_MASK, shadowRay);
            MATERIAL_ALPHA_TEST_PROCEED_SHADOW(shadowQuery, instanceDataIndex, materialBufferIndex)
            visibility = shadowQuery.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 0.0f : 1.0f;
        }

        irradiance += sunRadiance * sunCosine * visibility;
    }

    // L9: the point and spot Lights whose range reaches the hit's world grid cell (through their maps where they have one).
    const uint2 cellLights = ShadowDataCellLights(shadowDataIndex, position);

    for(uint shadowed = 0u; shadowed < cellLights.y; ++shadowed)
    {
        const uint lightIndex = ShadowDataCellLight(shadowDataIndex, cellLights, shadowed);

        if(lightIndex >= lightCount)
        {
            continue;
        }

        const GPULight light = SceneLightLoad(lightBufferIndex, lightIndex);
        float3 toLight;
        const float3 incidence = EvaluateSceneLightIncidence(light, position, toLight);
        const float cosine = saturate(dot(normal, toLight));

        if(cosine > 0.0f && all(isfinite(incidence)) && any(incidence > 0.0f))
        {
            irradiance += incidence * cosine * ShadowDataLocalVisibility(shadowDataIndex, probeLinearClamp, lightIndex,
                light.position, position, normal, 1u);
        }
    }

    // Further bounces: the previous frame's probes at the hit (the sky fills what they do not cover).
    const float4 probes = ProbeVolumeIrradiance(probeDataIndex, probeLinearClamp, position, normal, direction);
    irradiance += probes.rgb;

    return float4(albedo * INV_PI * irradiance + emission, distance);
}

[numthreads(64, 1, 1)]
void CSProbeTrace(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
    uint3 slot;
    uint slotIndex;
    int3 world;
    ProbeForGroup(group.x, slot, slotIndex, world);
    const float3 origin = float3(world) * updateSpacing;
    float4 result = ProbeTrace(origin, ProbeRayDirection(thread));
    result.rgb = all(isfinite(result.rgb)) ? result.rgb : 0.0f;
    RWByteAddressBuffer rays = ResourceDescriptorHeap[rayBufferIndex];
    rays.Store4((group.x * ProbeRays + thread) * 16u, asuint(result));
}

// The octahedral border texel (in tile coordinates, interior 1..interior) a border texel copies.
uint2 ProbeBorderSource(uint2 texel, uint interior)
{
    const uint last = interior + 1u;
    const bool cornerX = texel.x == 0u || texel.x == last;
    const bool cornerY = texel.y == 0u || texel.y == last;

    if(cornerX && cornerY)
    {
        return uint2(texel.x == 0u ? interior : 1u, texel.y == 0u ? interior : 1u);
    }

    if(texel.y == 0u || texel.y == last)
    {
        return uint2(last - texel.x, texel.y == 0u ? 1u : interior);
    }

    return uint2(texel.x == 0u ? 1u : interior, last - texel.y);
}

[numthreads(64, 1, 1)]
void CSProbeBlend(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
    uint3 slot;
    uint slotIndex;
    int3 world;
    ProbeForGroup(group.x, slot, slotIndex, world);
    RWByteAddressBuffer rays = ResourceDescriptorHeap[rayBufferIndex];
    g_rays[thread] = asfloat(rays.Load4((group.x * ProbeRays + thread) * 16u));

    // A slot the grid just gave this probe (or never traced) starts over.
    RWByteAddressBuffer coords = ResourceDescriptorHeap[coordUavIndex];
    const int4 stored = asint(coords.Load4(slotIndex * ProbeSlotRecordBytes));
    const bool restart = any(stored.xyz != world) || stored.w <= 0 ||
        coords.Load(slotIndex * ProbeSlotRecordBytes + 16u) != updateGeneration;
    GroupMemoryBarrierWithGroupSync();

    RWTexture2D<float4> irradianceTexture = ResourceDescriptorHeap[irradianceUavIndex];
    RWTexture2D<float2> depthTexture = ResourceDescriptorHeap[depthUavIndex];
    const uint2 irradianceOrigin = ProbeTileOrigin(slot, updateCounts, ProbeIrradianceTexels);
    const uint2 depthOrigin = ProbeTileOrigin(slot, updateCounts, ProbeDepthTexels);

    // Irradiance texels (36): cosine-weighted mean radiance over the rays.
    if(thread < ProbeIrradianceInterior * ProbeIrradianceInterior)
    {
        const uint2 texel = uint2(thread % ProbeIrradianceInterior, thread / ProbeIrradianceInterior);
        const float3 texelDirection = ProbeOctahedralDecode(
            (float2(texel) + 0.5f) / float(ProbeIrradianceInterior) * 2.0f - 1.0f);
        float3 sum = 0.0f;
        float weightSum = 0.0f;

        for(uint ray = 0u; ray < ProbeRays; ++ray)
        {
            const float weight = saturate(dot(texelDirection, ProbeRayDirection(ray)));
            sum += g_rays[ray].rgb * weight;
            weightSum += weight;
        }

        float3 value = weightSum > 0.0f ? sum / weightSum : 0.0f;
        const float3 previous = irradianceTexture[irradianceOrigin + 1u + texel].rgb;
        float blend = restart ? 0.0f : hysteresis;

        // Large changes (a light switched, a door opened) shorten the history.
        const float previousLuminance = dot(previous, float3(0.2126f, 0.7152f, 0.0722f));
        const float valueLuminance = dot(value, float3(0.2126f, 0.7152f, 0.0722f));

        if(abs(valueLuminance - previousLuminance) > 0.25f * max(previousLuminance, valueLuminance) + 1.0e-3f)
        {
            blend *= 0.5f;
        }

        value = lerp(value, all(isfinite(previous)) ? previous : value, blend);
        g_irradiance[thread] = value;
        irradianceTexture[irradianceOrigin + 1u + texel] = float4(value, 1.0f);
    }

    // Distance texels (196): sharp cosine-power-weighted mean distance and squared distance.
    for(uint index = thread; index < ProbeDepthInterior * ProbeDepthInterior; index += 64u)
    {
        const uint2 texel = uint2(index % ProbeDepthInterior, index / ProbeDepthInterior);
        const float3 texelDirection = ProbeOctahedralDecode((float2(texel) + 0.5f) / float(ProbeDepthInterior) * 2.0f - 1.0f);
        float2 sum = 0.0f;
        float weightSum = 0.0f;

        for(uint ray = 0u; ray < ProbeRays; ++ray)
        {
            const float weight = pow(saturate(dot(texelDirection, ProbeRayDirection(ray))), 50.0f);
            const float distance = min(abs(g_rays[ray].w), maxDistance);
            sum += float2(distance, distance * distance) * weight;
            weightSum += weight;
        }

        float2 value = weightSum > 0.0f ? sum / weightSum : float2(maxDistance, maxDistance * maxDistance);
        const float2 previous = depthTexture[depthOrigin + 1u + texel];
        value = lerp(value, all(isfinite(previous)) ? previous : value, restart ? 0.0f : hysteresis);
        g_depth[index] = value;
        depthTexture[depthOrigin + 1u + texel] = value;
    }

    GroupMemoryBarrierWithGroupSync();

    // Octahedral borders: irradiance 28 texels, distance 60.
    if(thread < 4u * (ProbeIrradianceInterior + 1u))
    {
        const uint side = thread / (ProbeIrradianceInterior + 1u);
        const uint step = thread % (ProbeIrradianceInterior + 1u);
        const uint last = ProbeIrradianceInterior + 1u;
        const uint2 texel = side == 0u ? uint2(step, 0u) : side == 1u ? uint2(last, step) : side == 2u ?
            uint2(last - step, last) : uint2(0u, last - step);
        const uint2 source = ProbeBorderSource(texel, ProbeIrradianceInterior) - 1u;
        irradianceTexture[irradianceOrigin + texel] =
            float4(g_irradiance[source.x + source.y * ProbeIrradianceInterior], 1.0f);
    }

    if(thread < 4u * (ProbeDepthInterior + 1u))
    {
        const uint side = thread / (ProbeDepthInterior + 1u);
        const uint step = thread % (ProbeDepthInterior + 1u);
        const uint last = ProbeDepthInterior + 1u;
        const uint2 texel = side == 0u ? uint2(step, 0u) : side == 1u ? uint2(last, step) : side == 2u ?
            uint2(last - step, last) : uint2(0u, last - step);
        const uint2 source = ProbeBorderSource(texel, ProbeDepthInterior) - 1u;
        depthTexture[depthOrigin + texel] = g_depth[source.x + source.y * ProbeDepthInterior];
    }

    if(thread == 0u)
    {
        coords.Store4(slotIndex * ProbeSlotRecordBytes, asuint(int4(world, restart ? 1 : min(stored.w + 1, 1 << 30))));
        coords.Store(slotIndex * ProbeSlotRecordBytes + 16u, updateGeneration);
    }
}
